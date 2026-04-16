#!/usr/bin/env bash
set -euo pipefail
ROOT=/home/sjn/db2025/rmdb
BUILD="$ROOT/build"
DB=inlj_join_smoke_db
RESULT="$ROOT/test_results/inlj_join_smoke.txt"
SERVER_LOG="$ROOT/test_results/inlj_join_smoke_server.log"
rm -rf "$BUILD/$DB"
mkdir -p "$ROOT/test_results"
cd "$BUILD"
./bin/rmdb "$DB" > "$SERVER_LOG" 2>&1 &
SERVER_PID=$!
cleanup() {
  kill $SERVER_PID >/dev/null 2>&1 || true
  wait $SERVER_PID >/dev/null 2>&1 || true
}
trap cleanup EXIT
sleep 1
python3 "$ROOT/test_results/scripts/rmdb_sql_runner.py" "$ROOT/test_results/scripts/inlj_join_smoke.sql"
cp "$BUILD/$DB/output.txt" "$RESULT"
