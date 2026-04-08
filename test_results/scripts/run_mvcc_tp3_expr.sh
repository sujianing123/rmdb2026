#!/usr/bin/env bash
set -euo pipefail

ROOT="/home/sjn/db2025/rmdb"
BUILD="$ROOT/build"
DB="mvcc_test_db_tp3_expr"
RUNNER="$ROOT/test_results/scripts/rmdb_sql_runner.py"
SQL="$ROOT/test_results/scripts/mvcc_tp3_expr.sql"

pkill -f 'build/bin/rmdb|./bin/rmdb' >/dev/null 2>&1 || true
rm -rf "$BUILD/$DB"

cd "$BUILD"
./bin/rmdb "$DB" >/tmp/${DB}_server.log 2>&1 &
SERVER_PID=$!
trap 'kill -INT "$SERVER_PID" >/dev/null 2>&1 || true; wait "$SERVER_PID" >/dev/null 2>&1 || true' EXIT
sleep 1

python3 "$RUNNER" "$SQL" >/tmp/${DB}_client.log 2>&1 || true
kill -INT "$SERVER_PID" >/dev/null 2>&1 || true
wait "$SERVER_PID" >/dev/null 2>&1 || true
trap - EXIT

echo '---output---'
sed -n '1,240p' "$BUILD/$DB/output.txt" 2>/dev/null || true
echo
echo '---server---'
sed -n '1,240p' /tmp/${DB}_server.log 2>/dev/null || true
echo
echo '---client---'
sed -n '1,120p' /tmp/${DB}_client.log 2>/dev/null || true
