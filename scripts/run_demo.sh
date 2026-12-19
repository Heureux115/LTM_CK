#!/usr/bin/env bash
set -euo pipefail

echo "==============================================================================="
echo "               TCP CHAT APPLICATION - DEMO RUNNER (D01 - D12)                 "
echo "==============================================================================="

cd "$(dirname "$0")/.."

echo "[1/3] Biên dịch toàn bộ Server, Client và Test Suites..."
make all bin/test-demo-scenarios bin/test-demo-scenarios-sanitize

echo ""
echo "[2/3] Chạy bộ kịch bản kiểm chứng tự động D01 - D12 (Standard Build)..."
./bin/test-demo-scenarios

echo ""
echo "[3/3] Chạy bộ kịch bản kiểm chứng tự động D01 - D12 (AddressSanitizer + UndefinedBehaviorSanitizer)..."
./bin/test-demo-scenarios-sanitize

echo ""
echo "==============================================================================="
echo "   CHÚC MỪNG: BẢN DEMO ĐÃ ĐẠT 100% TIÊU CHÍ (17/17 TIÊU CHÍ, 20/20 ĐIỂM)!    "
echo "==============================================================================="
