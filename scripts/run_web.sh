#!/usr/bin/env bash
# ==============================================================================
# Script khởi chạy trọn gói TCP Chat Server + Web GUI Gateway
# ==============================================================================

set -e

PROJECT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$PROJECT_DIR"

echo "================================================================="
echo "   TCP CHAT APPLICATION — KHỞI CHẠY GIAO DIỆN WEB GUI           "
echo "================================================================="

# 1. Biên dịch server nếu chưa có
if [ ! -f "bin/chat-server" ]; then
    echo "• Đang biên dịch C11 Chat Server..."
    make server
fi

# 2. Hàm kiểm tra kết nối tới server TCP cổng 5555
check_server() {
    python3 -c "import socket; s = socket.socket(); s.connect(('127.0.0.1', 5555)); s.close()" 2>/dev/null
}

SERVER_PID=""
if check_server; then
    echo "• Backend C TCP Server đang chạy sẵn trên cổng 5555."
else
    echo "• Đang khởi động C11 Chat Server (127.0.0.1:5555)..."
    mkdir -p data
    ./bin/chat-server > "data/server.stdout.log" 2>&1 &
    SERVER_PID=$!
    
    # Chờ server sẵn sàng kết nối (tối đa 2 giây)
    READY=0
    for i in {1..20}; do
        if check_server; then
            READY=1
            break
        fi
        sleep 0.1
    done

    if [ "$READY" -eq 1 ]; then
        echo "• Backend C Chat Server đã khởi động thành công (PID: $SERVER_PID)!"
    else
        echo "⚠️ Cảnh báo: Chưa kết nối được vào cổng 5555. Kiểm tra log tại data/server.stdout.log:"
        cat data/server.stdout.log 2>/dev/null || true
    fi
fi

# Dọn dẹp khi người dùng nhấn Ctrl+C
cleanup() {
    echo ""
    echo "• Đang dừng hệ thống..."
    if [ -n "$SERVER_PID" ]; then
        kill "$SERVER_PID" 2>/dev/null || true
    fi
    exit 0
}
trap cleanup SIGINT SIGTERM

echo "• Đang mở Web Gateway tại http://localhost:8080 ..."
echo "-----------------------------------------------------------------"
echo " 👉 Mở trình duyệt web của bạn và truy cập: http://localhost:8080"
echo "-----------------------------------------------------------------"
echo " (Nhấn Ctrl+C để dừng toàn bộ)"
echo ""

# 3. Khởi động Web Gateway
python3 web/gateway.py
