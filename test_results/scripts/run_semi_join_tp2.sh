#!/usr/bin/env bash
set -euo pipefail

ROOT="/home/sjn/db2025/rmdb"
DB="semi_join_test_db_tp2"
RUNNER="$ROOT/test_results/scripts/rmdb_sql_runner.py"
SQL="$ROOT/test_results/scripts/semi_join_tp2.sql"

pkill -f 'build/bin/rmdb' >/dev/null 2>&1 || true
rm -rf "$ROOT/$DB"

cd "$ROOT"
./build/bin/rmdb "$DB" >/tmp/${DB}_server.log 2>&1 &
SERVER_PID=$!
trap 'kill -INT "$SERVER_PID" >/dev/null 2>&1 || true; wait "$SERVER_PID" >/dev/null 2>&1 || true' EXIT
sleep 1

python3 "$RUNNER" "$SQL"
cat "$ROOT/$DB/output.txt"
