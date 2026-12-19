#!/usr/bin/env bash
# ==============================================================================
# Đo Unit & Integration Test Coverage bằng GCC + gcov (zero external dependencies)
# ==============================================================================

set -euo pipefail

PROJECT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$PROJECT_DIR"

COV_DIR="build/coverage"
rm -rf "$COV_DIR"
mkdir -p "$COV_DIR"

# Biên dịch các file nguồn thành .o có instrumentation (--coverage) để dùng chung
# giữa mọi test binary, tránh ghi đè .gcno/.gcda khi cùng compile một file nhiều lần.
COMMON_FLAGS="-Isrc -std=c11 -Wall -Wextra -Wpedantic -g -O0 --coverage"

echo "[1/3] Biên dịch mã nguồn src/ với --coverage..."
SRCS=(
    src/shared/buffer.c
    src/shared/frame.c
    src/shared/protocol.c
    src/client/transport.c
    src/server/db/db.c
    src/server/logging/logger.c
    src/server/net/listener.c
    src/server/net/connection.c
    src/server/core/session.c
    src/server/core/rate_limit.c
    src/server/core/router.c
    src/server/core/delivery.c
    src/server/core/delivery_scheduler.c
    src/server/core/request_cache.c
    src/server/services/password.c
    src/server/services/auth.c
    src/server/services/friends.c
    src/server/services/groups.c
    src/server/services/messages.c
    src/server/repos/user_repo.c
    src/server/repos/friend_repo.c
    src/server/repos/group_repo.c
    src/server/repos/message_repo.c
    src/server/repos/activity_repo.c
)

OBJS=()
for s in "${SRCS[@]}"; do
    obj="$COV_DIR/$(echo "$s" | tr '/' '_').o"
    cc $COMMON_FLAGS -c "$s" -o "$obj"
    OBJS+=("$obj")
done

# Các object phục vụ router/server
SHARED_OBJS=(
    "$COV_DIR/src_shared_buffer.c.o"
    "$COV_DIR/src_shared_frame.c.o"
    "$COV_DIR/src_shared_protocol.c.o"
)
SERVER_ROUTER_OBJS=(
    "$COV_DIR/src_server_net_connection.c.o"
    "$COV_DIR/src_server_core_session.c.o"
    "$COV_DIR/src_server_core_rate_limit.c.o"
    "$COV_DIR/src_server_core_router.c.o"
    "$COV_DIR/src_server_core_delivery.c.o"
    "$COV_DIR/src_server_core_delivery_scheduler.c.o"
    "$COV_DIR/src_server_core_request_cache.c.o"
    "$COV_DIR/src_server_logging_logger.c.o"
    "$COV_DIR/src_server_services_auth.c.o"
    "$COV_DIR/src_server_services_friends.c.o"
    "$COV_DIR/src_server_services_groups.c.o"
    "$COV_DIR/src_server_services_messages.c.o"
    "$COV_DIR/src_server_services_password.c.o"
    "$COV_DIR/src_server_repos_user_repo.c.o"
    "$COV_DIR/src_server_repos_friend_repo.c.o"
    "$COV_DIR/src_server_repos_group_repo.c.o"
    "$COV_DIR/src_server_repos_message_repo.c.o"
    "$COV_DIR/src_server_repos_activity_repo.c.o"
    "$COV_DIR/src_server_db_db.c.o"
    "${SHARED_OBJS[@]}"
)

echo "[2/3] Biên dịch và chạy toàn bộ 38 unit/integration test suites + chat-server coverage..."
build_and_run() {
    local name="$1"; shift
    cc -Isrc -std=c11 -Wall -Wextra -Wpedantic -g -O0 --coverage "$@" -o "$COV_DIR/$name"
    "$COV_DIR/$name" > /dev/null
    echo "  PASS  $name"
}

# Biên dịch chat-server coverage để test_system_load cũng phủ main.c & listener.c
cc -Isrc -std=c11 -Wall -Wextra -Wpedantic -g -O0 --coverage \
    src/server/main.c "$COV_DIR/src_server_net_listener.c.o" "${SERVER_ROUTER_OBJS[@]}" \
    -lcjson -lsqlite3 -lsodium -o "$COV_DIR/chat-server-cov"

build_and_run test-buffer          tests/unit/test_buffer.c "${SHARED_OBJS[0]}"
build_and_run test-frame           tests/unit/test_frame.c "${SHARED_OBJS[1]}" "${SHARED_OBJS[0]}"
build_and_run test-listener        tests/unit/test_listener.c "$COV_DIR/src_server_net_listener.c.o"
build_and_run test-client-transport tests/unit/test_client_transport.c "$COV_DIR/src_client_transport.c.o" "${SHARED_OBJS[@]}" -lcjson
build_and_run test-protocol        tests/unit/test_protocol.c "${SHARED_OBJS[@]}" -lcjson
build_and_run test-db              tests/unit/test_db.c "$COV_DIR/src_server_db_db.c.o" -lsqlite3
build_and_run test-password        tests/unit/test_password.c "$COV_DIR/src_server_services_password.c.o" -lsodium
build_and_run test-user-repo       tests/unit/test_user_repo.c "$COV_DIR/src_server_repos_user_repo.c.o" "$COV_DIR/src_server_services_password.c.o" "$COV_DIR/src_server_db_db.c.o" -lsqlite3 -lsodium
build_and_run test-activity-repo   tests/unit/test_activity_repo.c "$COV_DIR/src_server_repos_activity_repo.c.o" "$COV_DIR/src_server_repos_user_repo.c.o" "$COV_DIR/src_server_db_db.c.o" -lsqlite3
build_and_run test-logger          tests/unit/test_logger.c "$COV_DIR/src_server_logging_logger.c.o"
build_and_run test-friend-repo     tests/unit/test_friend_repo.c "$COV_DIR/src_server_repos_friend_repo.c.o" "$COV_DIR/src_server_repos_user_repo.c.o" "$COV_DIR/src_server_db_db.c.o" -lsqlite3
build_and_run test-message-repo    tests/unit/test_message_repo.c "$COV_DIR/src_server_repos_message_repo.c.o" "$COV_DIR/src_server_repos_friend_repo.c.o" "$COV_DIR/src_server_repos_user_repo.c.o" "$COV_DIR/src_server_repos_group_repo.c.o" "$COV_DIR/src_server_db_db.c.o" -lsqlite3
build_and_run test-group-repo      tests/unit/test_group_repo.c "$COV_DIR/src_server_repos_group_repo.c.o" "$COV_DIR/src_server_repos_user_repo.c.o" "$COV_DIR/src_server_services_password.c.o" "$COV_DIR/src_server_db_db.c.o" -lsqlite3 -lsodium

build_and_run test-server-lifecycle tests/unit/test_server_lifecycle.c "$COV_DIR/src_server_net_listener.c.o" "${SERVER_ROUTER_OBJS[@]}" -lcjson -lsqlite3 -lsodium

for t in \
    test_connection test_load_benchmark test_demo_scenarios \
    test_auth test_session test_login test_logout \
    test_friend_request test_friend_request_list test_friend_request_accept \
    test_friend_request_reject test_friend_remove test_friend_list test_presence \
    test_message_send test_message_ack test_message_history \
    test_delivery_tracker test_delivery_scheduler test_delivery_retry test_delivery_e2e \
    test_group_invites test_group_membership test_group_messages test_group_e2e; do
    name="${t//_/-}"
    build_and_run "$name" "tests/unit/$t.c" "${SERVER_ROUTER_OBJS[@]}" -lcjson -lsqlite3 -lsodium
done

# Chạy system load test với server coverage để thu thập cả src/server/main.c
cc -Isrc -std=c11 -Wall -Wextra -Wpedantic -g -O0 tests/unit/test_system_load.c \
    src/server/db/db.c src/shared/protocol.c src/shared/buffer.c src/shared/frame.c \
    -lcjson -lsqlite3 -o "$COV_DIR/test-system-load"
CHAT_SERVER_BIN="$PROJECT_DIR/$COV_DIR/chat-server-cov" "$COV_DIR/test-system-load" > /dev/null
echo "  PASS  test-system-load"

echo "[3/3] Tổng hợp báo cáo gcov (Line Coverage cho src/)..."
python3 - "$COV_DIR" "${SRCS[@]}" "src/server/main.c" <<'PYEOF'
import os, re, subprocess, sys

cov_dir = sys.argv[1]
srcs = sys.argv[2:]

total_lines = 0
total_hit = 0
rows = []

for src in srcs:
    if src == "src/server/main.c":
        gcda_prefix = os.path.join(cov_dir, "chat-server-cov-main")
        # GCC may emit chat-server-cov-main.gcda or main.gcda inside cov_dir
        candidates = [
            gcda_prefix + ".gcda",
            os.path.join(cov_dir, "main.gcda"),
        ]
        gcno_candidates = [c[:-5] + ".gcno" for c in candidates]
        target = next((c for c in gcno_candidates if os.path.exists(c)), None)
        if not target:
            continue
        cmd = ["gcov", "-n", "-o", target, src]
    else:
        obj = os.path.join(cov_dir, src.replace("/", "_") + ".o")
        cmd = ["gcov", "-n", "-o", obj, src]

    env = os.environ.copy()
    env["LC_ALL"] = "C"
    out = subprocess.run(cmd, capture_output=True, text=True, env=env).stdout
    lines_m = None
    cur_file = None
    for line in out.splitlines():
        if line.startswith("File '"):
            cur_file = line.split("'")[1]
        elif cur_file and (cur_file == src or cur_file.endswith("/" + src)):
            m = re.search(r"Lines executed:([\d.]+)% of (\d+)", line)
            if m:
                pct = float(m.group(1))
                nlines = int(m.group(2))
                hit = round(pct * nlines / 100.0)
                rows.append((src, hit, nlines, pct))
                total_hit += hit
                total_lines += nlines
                cur_file = None

print(f"\n{'File':<42} {'Hit':>6} {'Total':>6} {'Coverage':>9}")
print("-" * 67)
for src, hit, nlines, pct in sorted(rows, key=lambda r: r[3]):
    print(f"{src:<42} {hit:>6} {nlines:>6} {pct:>8.2f}%")
print("-" * 67)
overall = (100.0 * total_hit / total_lines) if total_lines else 0.0
print(f"{'TOTAL (src/)':<42} {total_hit:>6} {total_lines:>6} {overall:>8.2f}%")
PYEOF
