#!/usr/bin/env python3
import os
import shutil
import socket
import subprocess
import time


ROOT = "/home/sjn/db2025/rmdb"
BUILD_DIR = os.path.join(ROOT, "build")
BIN = os.path.join(BUILD_DIR, "bin", "rmdb")
DB_NAME = "performance_full_load_check_db"
DB_DIR = os.path.join(BUILD_DIR, DB_NAME)
LOG = os.path.join(ROOT, "test_results", "performance_full_load_check_server.log")
PORT = 8765


def cleanup():
    if os.path.exists(DB_DIR):
        shutil.rmtree(DB_DIR)


def start_server():
    logf = open(LOG, "w", encoding="utf-8")
    proc = subprocess.Popen([BIN, DB_NAME], cwd=BUILD_DIR, stdout=logf, stderr=subprocess.STDOUT)
    deadline = time.time() + 15
    while time.time() < deadline:
        try:
            with socket.create_connection(("127.0.0.1", PORT), timeout=0.5):
                return proc, logf
        except OSError:
            time.sleep(0.1)
    raise RuntimeError("server did not start")


def stop_server(proc, logf):
    try:
        proc.terminate()
        proc.wait(timeout=5)
    except Exception:
        proc.kill()
        proc.wait(timeout=5)
    logf.close()


def run_sqls(sqls):
    out = []
    with socket.create_connection(("127.0.0.1", PORT), timeout=5) as sock:
        sock.settimeout(30)
        for sql in sqls:
            sock.sendall(sql.encode())
            data = sock.recv(65536)
            out.append(data.decode(errors="ignore").strip("\x00"))
    return out


def main():
    cleanup()
    proc, logf = start_server()
    try:
        create_and_load_sqls = [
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
        load_responses = run_sqls(create_and_load_sqls)
        failures = []
        for sql, resp in zip(create_and_load_sqls, load_responses):
            if "failure" in resp.lower() or "abort" in resp.lower():
                failures.append((sql, resp))

        count_sqls = [
            "select count(*) as warehouse_rows from warehouse;",
            "select count(*) as district_rows from district;",
            "select count(*) as customer_rows from customer;",
            "select count(*) as history_rows from history;",
            "select count(*) as new_orders_rows from new_orders;",
            "select count(*) as orders_rows from orders;",
            "select count(*) as order_line_rows from order_line;",
            "select count(*) as item_rows from item;",
            "select count(*) as stock_rows from stock;",
        ]
        count_responses = run_sqls(count_sqls)

        print("LOAD_FAILURES", len(failures))
        for sql, resp in failures:
            print("SQL:", sql)
            print("RESP:", resp)
        for sql, resp in zip(count_sqls, count_responses):
            print("COUNT_SQL:", sql)
            print(resp)
        print("SERVER_LOG", LOG)
    finally:
        stop_server(proc, logf)


if __name__ == "__main__":
    main()
