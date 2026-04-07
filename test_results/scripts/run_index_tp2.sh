#!/usr/bin/env bash
set -euo pipefail
pkill -f 'build/bin/rmdb' >/dev/null 2>&1 || true
rm -rf /home/sjn/db2025/rmdb/index_test_db_tp2
cd /home/sjn/db2025/rmdb
(timeout -s INT 10s ./build/bin/rmdb index_test_db_tp2 > /tmp/index_tp2_server.log 2>&1) &
server=$!
sleep 1
python3 /home/sjn/db2025/rmdb/test_results/scripts/rmdb_sql_runner.py /home/sjn/db2025/rmdb/test_results/scripts/index_tp2.sql > /tmp/index_tp2_client.log 2>&1 || true
wait $server || true
echo '---output---'
sed -n '1,240p' /home/sjn/db2025/rmdb/index_test_db_tp2/output.txt 2>/dev/null || true
echo
echo '---server-tail---'
tail -n 120 /tmp/index_tp2_server.log
echo
echo '---client---'
sed -n '1,80p' /tmp/index_tp2_client.log
