#!/usr/bin/env bash
set -euo pipefail

ROOT="/home/sjn/db2025/rmdb"
BUILD="$ROOT/build"
RUNNER="$ROOT/test_results/scripts/rmdb_sql_runner.py"
LAST_PID=0

start_server() {
    local db_name="$1"
    local log_file="$2"
    (
        cd "$BUILD"
        exec ./bin/rmdb "$db_name" >"$log_file" 2>&1
    ) &
    LAST_PID=$!
}

run_case() {
    local case_name="$1"
    local db_name="$2"
    local sql_before="$3"
    local sql_after="$4"

    echo "===== ${case_name} ====="
    echo "before-crash sql: $sql_before"
    sed 's/^/  /' "$sql_before"
    echo "after-restart sql: $sql_after"
    sed 's/^/  /' "$sql_after"
    rm -rf "$BUILD/$db_name"

    local before_log="$ROOT/test_results/scripts/${case_name}_before.log"
    local after_log="$ROOT/test_results/scripts/${case_name}_after.log"

    local pid_before
    start_server "$db_name" "$before_log"
    pid_before=$LAST_PID
    sleep 1
    python3 "$RUNNER" "$sql_before"
    wait "$pid_before" || true

    local pid_after
    start_server "$db_name" "$after_log"
    pid_after=$LAST_PID
    sleep 1
    python3 "$RUNNER" "$sql_after"
    sleep 1

    local output_file="$BUILD/$db_name/output.txt"
    echo "output file: $output_file"
    if [[ -f "$output_file" ]]; then
        cat "$output_file"
    else
        echo "(missing output.txt)"
    fi

    if [[ -f "$BUILD/$db_name/restart.meta" ]]; then
        python3 - "$BUILD/$db_name/restart.meta" <<'PY'
import struct
import sys
path = sys.argv[1]
with open(path, "rb") as f:
    data = f.read(4)
offset = struct.unpack("i", data)[0] if len(data) == 4 else 0
print(f"restart.meta offset: {offset}")
PY
    fi

    kill -INT "$pid_after" >/dev/null 2>&1 || true
    wait "$pid_after" || true
    echo
}

run_case \
    "tp9_case1_no_checkpoint" \
    "recovery_test_db_tp9_case1" \
    "$ROOT/test_results/scripts/recovery_tp9_case1_before_crash.sql" \
    "$ROOT/test_results/scripts/recovery_tp9_case1_after_restart.sql"

run_case \
    "tp9_case2_with_checkpoint" \
    "recovery_test_db_tp9_case2" \
    "$ROOT/test_results/scripts/recovery_tp9_case2_before_crash.sql" \
    "$ROOT/test_results/scripts/recovery_tp9_case2_after_restart.sql"

run_case \
    "tp9_case3_index_recovery" \
    "recovery_test_db_tp9_case3" \
    "$ROOT/test_results/scripts/recovery_tp9_case3_before_crash.sql" \
    "$ROOT/test_results/scripts/recovery_tp9_case3_after_restart.sql"
