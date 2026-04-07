#!/usr/bin/env bash
set -euo pipefail

ROOT="/home/sjn/db2025/rmdb"
DB="optimizer_test_db_tp3_small"
RUNNER="$ROOT/test_results/scripts/rmdb_sql_runner.py"
GENERATOR="$ROOT/test_results/scripts/generate_explain_tp3_small_sql.py"
SQL="/tmp/explain_tp3_small.sql"

pkill -f 'build/bin/rmdb' >/dev/null 2>&1 || true
rm -rf "$ROOT/$DB"
python3 "$GENERATOR" "$SQL" >/dev/null

cd "$ROOT"
./build/bin/rmdb "$DB" >/tmp/${DB}_server.log 2>&1 &
SERVER_PID=$!
trap 'kill -INT "$SERVER_PID" >/dev/null 2>&1 || true; wait "$SERVER_PID" >/dev/null 2>&1 || true' EXIT
sleep 1

python3 "$RUNNER" "$SQL"
cat "$ROOT/$DB/output.txt"
