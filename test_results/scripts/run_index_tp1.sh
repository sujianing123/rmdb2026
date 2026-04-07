#!/usr/bin/env bash
set -euo pipefail
pkill -f 'build/bin/rmdb' >/dev/null 2>&1 || true
rm -rf /home/sjn/db2025/rmdb/index_test_db_tp1
cd /home/sjn/db2025/rmdb
(timeout -s INT 8s ./build/bin/rmdb index_test_db_tp1 > /tmp/index_tp1_server.log 2>&1) &
server=$!
sleep 1
python3 /home/sjn/db2025/rmdb/test_results/scripts/rmdb_sql_runner.py /home/sjn/db2025/rmdb/test_results/scripts/index_tp1.sql > /tmp/index_tp1_client.log 2>&1 || true
wait $server || true
echo '---output---'
sed -n '1,240p' /home/sjn/db2025/rmdb/index_test_db_tp1/output.txt 2>/dev/null || true
echo
echo '---server---'
sed -n '1,240p' /tmp/index_tp1_server.log
echo
echo '---client---'
sed -n '1,80p' /tmp/index_tp1_client.log
