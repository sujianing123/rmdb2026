#!/usr/bin/env python3
import os
import shutil
import socket
import subprocess
import threading
import time


ROOT = "/home/sjn/db2025/rmdb"
BUILD_BIN = os.path.join(ROOT, "build", "bin", "rmdb")
DB_NAME = "performance_phase_check_db"
DB_DIR = os.path.join(ROOT, DB_NAME)
SERVER_LOG = os.path.join(ROOT, "test_results", "performance_phase_server.log")
PORT = 8765
THREADS = int(os.environ.get("RMDB_PERF_THREADS", "4"))
LOOPS = int(os.environ.get("RMDB_PERF_LOOPS", "20"))


def cleanup_db():
    if os.path.exists(DB_DIR):
        shutil.rmtree(DB_DIR)


def start_server():
    logf = open(SERVER_LOG, "w", encoding="utf-8")
    proc = subprocess.Popen(
        [BUILD_BIN, DB_NAME],
        cwd=ROOT,
        stdout=logf,
        stderr=subprocess.STDOUT,
    )
    deadline = time.time() + 15
    while time.time() < deadline:
        try:
            with socket.create_connection(("127.0.0.1", PORT), timeout=0.5):
                return proc, logf
        except OSError:
            time.sleep(0.1)
    raise RuntimeError("server did not start in time")


def stop_server(proc, logf):
    try:
        proc.terminate()
        proc.wait(timeout=5)
    except Exception:
        proc.kill()
        proc.wait(timeout=5)
    logf.close()


def run_sqls(sqls):
    res = []
    with socket.create_connection(("127.0.0.1", PORT), timeout=5) as sock:
        sock.settimeout(5)
        for sql in sqls:
            sock.sendall(sql.encode())
            data = sock.recv(65536)
            res.append(data.decode(errors="ignore").strip("\x00"))
    return res


def worker(worker_id, loops, results):
    local = []
    try:
        with socket.create_connection(("127.0.0.1", PORT), timeout=5) as sock:
            sock.settimeout(5)
            for i in range(loops):
                order_id = 10000 + worker_id * 1000 + i
                stmts = [
                    "begin;",
                    "select d_next_o_id, d_tax from district where d_id=1 and d_w_id=1;",
                    f"update district set d_next_o_id={order_id} where d_id=1 and d_w_id=1;",
                    f"insert into orders values ({order_id}, 1, 1, 1, '2023-06-03 19:25:47', 26, 5, 1);",
                    f"insert into new_orders values ({order_id}, 1, 1);",
                    "select s_quantity, s_data, s_dist_01, s_dist_02, s_dist_03, s_dist_04, s_dist_05, s_dist_06, s_dist_07, s_dist_08, s_dist_09, s_dist_10 from stock where s_i_id=10 and s_w_id=1;",
                    "update stock set s_quantity=7 where s_i_id=10 and s_w_id=1;",
                    f"insert into order_line values ({order_id}, 1, 1, 1, 10, 1, '2023-06-03 19:25:47', 7, 286.625000, 'VF2uQHlDhtxa5dKhPwWyCqgY');",
                    "commit;",
                    "begin;",
                    "update warehouse set w_ytd=w_ytd+10.5 where w_id=1;",
                    "update district set d_ytd=d_ytd+10.5 where d_w_id=1 and d_id=1;",
                    "update customer set c_balance=130.0, c_delivery_cnt=c_delivery_cnt+1 where c_w_id=1 and c_d_id=1 and c_id=1;",
                    "commit;",
                ]
                for sql in stmts:
                    sock.sendall(sql.encode())
                    resp = sock.recv(65536).decode(errors="ignore").strip("\x00")
                    if "abort" in resp.lower() or "failure" in resp.lower():
                        local.append(f"worker={worker_id} loop={i} sql={sql} resp={resp}")
                        return
    except Exception as exc:
        local.append(f"worker={worker_id} exception={exc}")
    finally:
        results.extend(local)


def main():
    cleanup_db()
    proc, logf = start_server()
    try:
        setup_sqls = [
            "set output_file off",
            "create table warehouse (w_id int, w_name char(10), w_street_1 char(20),w_street_2 char(20), w_city char(20), w_state char(2), w_zip char(9), w_tax float, w_ytd float);",
            "create table district (d_id int, d_w_id int, d_name char(10), d_street_1 char(20), d_street_2 char(20), d_city char(20), d_state char(2), d_zip char(9), d_tax float, d_ytd float, d_next_o_id int);",
            "create table customer (c_id int, c_d_id int, c_w_id int, c_first char(16), c_middle char(2), c_last char(16), c_street_1 char(20), c_street_2 char(20), c_city char(20), c_state char(2), c_zip char(9), c_phone char(16), c_since char(30), c_credit char(2), c_credit_lim int, c_discount float, c_balance float, c_ytd_payment float, c_payment_cnt int, c_delivery_cnt int, c_data char(50));",
            "create table history (h_c_id int, h_c_d_id int, h_c_w_id int, h_d_id int, h_w_id int, h_date char(19), h_amount float, h_data char(24));",
            "create table new_orders (no_o_id int, no_d_id int, no_w_id int);",
            "create table orders (o_id int, o_d_id int, o_w_id int, o_c_id int, o_entry_d char(19), o_carrier_id int, o_ol_cnt int, o_all_local int);",
            "create table order_line (ol_o_id int, ol_d_id int, ol_w_id int, ol_number int, ol_i_id int, ol_supply_w_id int, ol_delivery_d char(30), ol_quantity int, ol_amount float, ol_dist_info char(24));",
            "create table item (i_id int, i_im_id int, i_name char(24), i_price float, i_data char(50));",
            "create table stock (s_i_id int, s_w_id int, s_quantity int, s_dist_01 char(24), s_dist_02 char(24), s_dist_03 char(24), s_dist_04 char(24), s_dist_05 char(24), s_dist_06 char(24), s_dist_07 char(24), s_dist_08 char(24), s_dist_09 char(24), s_dist_10 char(24), s_ytd float, s_order_cnt int, s_remote_cnt int, s_data char(50));",
            "create index warehouse (w_id);",
            "create index district (d_id,d_w_id);",
            "create index customer (c_id,c_d_id,c_w_id);",
            "create index new_orders (no_o_id,no_d_id,no_w_id);",
            "create index orders (o_id,o_d_id,o_w_id);",
            "create index item (i_id);",
            "create index stock (s_i_id,s_w_id);",
            "create index order_line (ol_o_id,ol_d_id,ol_w_id);",
            "load ../../src/test/performance_test/table_data/warehouse.csv into warehouse;",
            "load ../../src/test/performance_test/table_data/district.csv into district;",
            "load ../../src/test/performance_test/table_data/customer.csv into customer;",
            "load ../../src/test/performance_test/table_data/history.csv into history;",
            "load ../../src/test/performance_test/table_data/new_orders.csv into new_orders;",
            "load ../../src/test/performance_test/table_data/orders.csv into orders;",
            "load ../../src/test/performance_test/table_data/order_line.csv into order_line;",
            "load ../../src/test/performance_test/table_data/item.csv into item;",
            "load ../../src/test/performance_test/table_data/stock.csv into stock;",
        ]
        setup_responses = run_sqls(setup_sqls)

        failures = []
        for sql, resp in zip(setup_sqls, setup_responses):
            if "failure" in resp.lower() or "abort" in resp.lower():
                failures.append(f"setup sql={sql} resp={resp}")

        worker_failures = []
        threads = [
            threading.Thread(target=worker, args=(idx, LOOPS, worker_failures))
            for idx in range(THREADS)
        ]
        for t in threads:
            t.start()
        for t in threads:
            t.join()

        alive = False
        probe_resp = ""
        try:
            probe_resp = run_sqls(["select count(*) as c from orders;"])[0]
            alive = "failure" not in probe_resp.lower()
        except Exception as exc:
            probe_resp = f"probe exception={exc}"

        print("SETUP_FAILURES", len(failures))
        print("THREADS", THREADS)
        print("LOOPS", LOOPS)
        for item in failures:
            print(item)
        print("WORKER_FAILURES", len(worker_failures))
        for item in worker_failures:
            print(item)
        print("SERVER_ALIVE", alive)
        print("PROBE_RESPONSE_BEGIN")
        print(probe_resp)
        print("PROBE_RESPONSE_END")
        print("SERVER_LOG", SERVER_LOG)
    finally:
        stop_server(proc, logf)


if __name__ == "__main__":
    main()
