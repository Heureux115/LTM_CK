# TCP Chat Application

Bài tập lớn môn Lập trình mạng: Ứng dụng trò chuyện trực tuyến viết bằng **C11** trên **Linux**, sử dụng **TCP Socket Non-blocking**, vòng lặp sự kiện **`poll()`**, giao thức JSON qua **Length-prefix Framing (4 byte big-endian)** và cơ sở dữ liệu **SQLite (WAL Mode)**.

---

## Tổng quan kết quả kiểm chứng

- **Phạm vi:** Đáp ứng đầy đủ **17/17 tiêu chí kỹ thuật (R01–R17, 20/20 điểm)**.
- **Kiểm thử tự động:** **40 test suites / 300 test cases — 100% PASS** trên cả bản chuẩn (`make test`) lẫn AddressSanitizer + UndefinedBehaviorSanitizer (`make test-sanitize`):
  - **38** bộ unit/integration tests (**282** test cases).
  - **1** bộ demo tự động `test_demo_scenarios` (**12** kịch bản D01–D12).
  - **1** bộ load & stress test hệ thống `test_system_load` (**6** kịch bản chạy tiến trình `chat-server` thật).
- **Line Coverage (`make coverage`, đo bằng `gcc --coverage` + `gcov`):** **72.99%** (`6.997 / 9.586` dòng trên toàn bộ 25 file trong `src/`). *Ghi chú: một số nhánh xử lý lỗi hiếm và `rate_limit.c`/`client/transport.c` chưa có test riêng; có thể bổ sung thêm test nếu yêu cầu vượt 90%.*
- **An toàn tài nguyên:** **Delta = 0 FDs** sau 1.000 chu kỳ connect/login/send/disconnect (`T56`) và sau kịch bản tải/backpressure 50 kết nối (`test_system_load`).

---

## Hướng dẫn biên dịch & chạy

### 1. Yêu cầu môi trường
- Hệ điều hành: Linux (Ubuntu/Debian, Fedora, Arch Linux).
- Trình biên dịch: `gcc` (hỗ trợ C11, kèm `gcov` để đo coverage).
- Thư viện phát triển: `sqlite3`, `libsodium`, `cjson`.
- Công cụ: `make`, `bash`, `python3` (dùng cho Web GUI gateway và tổng hợp báo cáo `gcov`, không cần cài thêm package ngoài).

### 2. Biên dịch
```sh
# Biên dịch Server + CLI Client
make all

# Hoặc biên dịch riêng lẻ
make server
make client
```
Các file thực thi được tạo tại `bin/`:
- `bin/chat-server`: Máy chủ TCP Chat Server.
- `bin/chat-client`: Máy khách dòng lệnh tương tác (Interactive CLI Client).

### 3. Chạy Server
```sh
./bin/chat-server
```
- Mặc định lắng nghe tại `127.0.0.1:5555`.
- Hỗ trợ cấu hình qua biến môi trường: `CHAT_HOST`, `CHAT_PORT` (`0..65535`), `CHAT_DB_PATH`, `CHAT_LOG_PATH`. *(Riêng `CHAT_DISABLE_RATE_LIMIT=1` chỉ dùng khi chạy stress test trong `test_system_load`; mặc định server luôn **bật** rate limit.)*
- Tự động khởi tạo SQLite tại `data/chat.db` (Schema v5, WAL Mode, quyền `0700`/`0600`).
- Tự động ghi log tại `data/server.log` (xoay vòng 5 MiB, tối đa 3 file backup, lọc chống log forging, quyền `0600`).
- Tích hợp Rate Limiter token-bucket (20 req/s burst 40, 10 ack/s burst 20, 5 auth/phút/IP, 2 Argon2id/s toàn cục).
- Hỗ trợ dừng an toàn (`Ctrl+C` / `SIGTERM`): phát sự kiện `server.shutdown` và xả hàng đợi non-blocking trước khi đóng kết nối.

### 4. Chạy CLI Client
```sh
./bin/chat-client
# Hoặc chỉ định host/port:
./bin/chat-client 127.0.0.1 5555
```
Client tự động nhận `connection.ready`, phản hồi `heartbeat.pong`, sinh `client_msg_id` ngẫu nhiên chống trùng tin, hỗ trợ nhập mật khẩu ẩn trên TTY, lọc mã điều khiển ANSI từ mạng và tự gửi `delivery.ack` khi nhận push tin nhắn.

**Danh sách lệnh CLI:**

| Lệnh | Ý nghĩa |
|---|---|
| `/register <user> [pass]` | Đăng ký tài khoản mới (băm Argon2id; bỏ trống `pass` trên TTY để nhập ẩn) |
| `/login <user> [pass]` | Đăng nhập (bỏ trống `pass` trên TTY để nhập ẩn) |
| `/logout` | Đăng xuất an toàn, giải phóng phiên và đóng kết nối |
| `/friend_request <user>` | Gửi lời mời kết bạn |
| `/friend_requests [incoming\|outgoing] [after]` | Xem danh sách lời mời kết bạn đang chờ |
| `/friend_accept <req_id>` | Chấp nhận lời mời kết bạn |
| `/friend_reject <req_id>` | Từ chối lời mời kết bạn |
| `/friend_remove <user_id>` | Hủy kết bạn (giữ lại lịch sử tin nhắn cũ) |
| `/friends [after]` | Xem danh sách bạn bè kèm trạng thái Online/Offline |
| `/send <user_id> <text>` | Gửi tin nhắn 1-1 |
| `/chat <user_id>` | Vào chế độ chat liên tục 1-1 |
| `/history <user_id> [after]` | Xem lịch sử tin nhắn 1-1 |
| `/group_create <name> <pub\|priv>` | Tạo nhóm chat (`public`/`pub` hoặc `private`/`priv`) |
| `/group_list [after]` | Xem danh sách nhóm đang hoạt động |
| `/group_closed_list [after]` | Xem danh sách nhóm đã đóng |
| `/group_members <group_id> [after]` | Xem thành viên nhóm |
| `/group_invite <group_id> <user>` | Mời người dùng vào nhóm |
| `/group_invites [after]` | Xem lời mời vào nhóm đang chờ |
| `/group_accept <inv_id>` | Chấp nhận lời mời vào nhóm |
| `/group_reject <inv_id>` | Từ chối lời mời vào nhóm |
| `/group_send <group_id> <text>` | Gửi tin nhắn vào nhóm |
| `/group_chat <group_id>` | Vào chế độ chat liên tục trong nhóm |
| `/group_leave <group_id>` | Rời nhóm (nếu chủ nhóm rời sẽ đóng nhóm logic) |
| `/group_remove <grp_id> <user_id>` | Chủ nhóm xóa thành viên khỏi nhóm |
| `/group_transfer <grp_id> <new_owner>` | Chuyển quyền chủ nhóm |
| `/back` | Thoát chế độ chat (`/chat` hoặc `/group_chat`) |
| `/ping` | Kiểm tra độ trễ kết nối |
| `/help` | Hiển thị trợ giúp |
| `/close` hoặc `/quit` | Đóng kết nối và thoát |

### 5. Chạy Web GUI (tùy chọn, không cần thư viện ngoài)
```sh
# Tự động biên dịch/bật chat-server và khởi chạy WebSocket↔TCP Gateway (cổng 8080)
./scripts/run_web.sh

# Hoặc chạy gateway trực tiếp khi server đã bật:
make web
```

### 6. Chạy Desktop GUI (tùy chọn, GTK3 + WebKit2GTK + libnotify)
```sh
# Biên dịch riêng Desktop GUI (giữ `make all` không phụ thuộc thư viện đồ họa)
make gui

# Khởi chạy sau khi đã bật ./bin/chat-server
./bin/chat-gui
# Hoặc chỉ định host/port:
./bin/chat-gui 127.0.0.1 5555
```
*Yêu cầu gói hệ thống khi build `make gui`: `webkit2gtk-4.1`, `gtk+-3.0`, `libnotify`.*

---

## Demo, kiểm thử & đo Coverage

```sh
# Chạy 12 kịch bản demo tự động D01–D12 (Standard + ASan/UBSan)
make demo

# Chạy toàn bộ 40 test suites (Standard)
make test

# Chạy toàn bộ 40 test suites với AddressSanitizer + UndefinedBehaviorSanitizer
make test-sanitize

# Chỉ chạy bộ system load & stress test (6 kịch bản trên chat-server thật)
make test-load
# Chế độ tải nặng hơn:
CHAT_LOAD_HEAVY=1 ./bin/test-system-load

# Đo line coverage toàn bộ src/ bằng gcc --coverage + gcov
make coverage

# Dọn file biên dịch
make clean
```

### 12 kịch bản Demo (`make demo`)
- **D01:** TCP Framing 4-byte big-endian (chunked & coalesced frames).
- **D02:** Non-blocking I/O & `poll()` phục vụ nhiều client đồng thời.
- **D03:** Đăng ký tài khoản, băm Argon2id, chặn trùng username.
- **D04:** Quản lý phiên, chặn đăng nhập song song (`ALREADY_ONLINE`), logout.
- **D05:** Vòng đời kết bạn (mời, từ chối, chấp nhận, hủy kết bạn).
- **D06:** Phát sự kiện `presence.changed` thời gian thực khi online/offline.
- **D07:** Nhắn tin 1-1 UTF-8 tiếng Việt, phân quyền bạn bè & ACK.
- **D08:** Lưu tin nhắn offline và replay khi đăng nhập lại.
- **D09:** Nhóm Public/Private, quyền mời và trần 50 thành viên.
- **D10:** Xóa thành viên, chuyển quyền owner và đóng nhóm logic khi owner rời.
- **D11:** Fan-out tin nhắn nhóm, snapshot người nhận và cô lập ACK.
- **D12:** File logger ISO-8601, log rotation 5 MiB, redact mật khẩu/nội dung.

### Thống kê 40 Test Suites (300 test cases — 100% PASS)

| STT | Suite | Nội dung kiểm thử | Số case |
|:---:|---|---|:---:|
| 1 | `test_buffer` | ByteBuffer append, consume, giới hạn bộ nhớ | 8 |
| 2 | `test_frame` | Header 4 byte big-endian, ghép mảnh, kiểm tra trần frame | 8 |
| 3 | `test_listener` | TCP socket non-blocking, bind, listen, accept | 3 |
| 4 | `test_connection` | Vòng đời kết nối, ready, heartbeat, timeout 10s/60s, rate limit, replay cache | 20 |
| 5 | `test_client_transport` | Auto-pong, auto-ACK, CLI friends/logout, che mật khẩu & lọc ANSI | 8 |
| 6 | `test_protocol` | JSON, UTF-8/UTF-16 surrogate validation, `RATE_LIMITED`, `server.shutdown`, nonce | 11 |
| 7 | `test_db` | SQLite WAL mode, foreign keys, migrations v1–v5, integrity check | 6 |
| 8 | `test_password` | Băm/xác thực Argon2id (`libsodium`), `password_wipe` | 6 |
| 9 | `test_user_repo` | User CRUD, prepared statements chống SQL injection | 6 |
| 10 | `test_activity_repo` | Bảng `activity_logs`, audit trail | 6 |
| 11 | `test_logger` | File logger, log rotation 5 MiB, chống log forging & redact bí mật | 6 |
| 12 | `test_server_lifecycle` | Busy timeout, schema invariants, graceful shutdown, cache eviction | 4 |
| 13 | `test_load_benchmark` | Resource audit 1.000 chu kỳ (`T56`) & benchmark 50 client E2E (`T59`) | 2 |
| 14 | `test_auth` | `auth.register`, validate dữ liệu, audit log | 6 |
| 15 | `test_session` | SessionManager 2 chiều, Router Authentication Gate | 6 |
| 16 | `test_login` | `auth.login`, dummy hash chống timing attack | 6 |
| 17 | `test_logout` | `auth.logout`, unbind session, cleanup | 6 |
| 18 | `test_friend_repo` | Canonical pair `[user_low, user_high]`, chống mời chéo | 6 |
| 19 | `test_friend_request` | `friend.request.send` & push `friend.request.received` | 7 |
| 20 | `test_friend_request_list` | `friend.request.list`, incoming/outgoing, cursor | 8 |
| 21 | `test_friend_request_accept` | `friend.request.accept`, atomic friendship & push | 8 |
| 22 | `test_friend_request_reject` | `friend.request.reject`, phân quyền recipient | 8 |
| 23 | `test_friend_remove` | `friend.remove`, bảo toàn lịch sử tin nhắn | 8 |
| 24 | `test_friend_list` | `friend.list` kèm snapshot online/offline | 8 |
| 25 | `test_presence` | Broadcast `presence.changed` khi login/logout/disconnect | 8 |
| 26 | `test_message_repo` | Message Repo, `client_msg_id` idempotent, history | 8 |
| 27 | `test_message_send` | `direct.send`, push `direct.message`, offline storage | 8 |
| 28 | `test_message_ack` | `delivery.ack` batch, giải phóng in-flight slot | 8 |
| 29 | `test_message_history` | `direct.history` phân trang cursor | 8 |
| 30 | `test_delivery_tracker` | Tracker RAM 32 slots/user, deadline 15s | 8 |
| 31 | `test_delivery_scheduler` | Round-robin pending DM/Group, backpressure 256 KiB / 1 MiB | 8 |
| 32 | `test_delivery_retry` | Retry quá hạn 15s, tối đa 3 lần, fatal timeout | 8 |
| 33 | `test_delivery_e2e` | Delivery & replay end-to-end | 6 |
| 34 | `test_group_repo` | `chat_groups`, `group_members`, `group_invitations`, `group_messages` | 10 |
| 35 | `test_group_invites` | Nhóm Public/Private, trần 50 thành viên, accept/reject | 9 |
| 36 | `test_group_membership` | Remove member, transfer owner, đóng nhóm logic khi owner rời | 8 |
| 37 | `test_group_messages` | `group.send`, idempotency, snapshot receipt, group ACK | 8 |
| 38 | `test_group_e2e` | Group offline replay & boundaries E2E | 6 |
| 39 | `test_demo_scenarios` | 12 kịch bản demo tự động D01–D12 | 12 |
| 40 | `test_system_load` | 6 kịch bản load & stress test trên `chat-server` thật | 6 |
| **Tổng** | **40 Test Suites** | **100% PASS (Standard + ASan/UBSan)** | **300** |

---

## Kết quả Load Test & Benchmark thực tế

### 1. In-process Benchmark (`test_load_benchmark`)
- **T56 (1.000 chu kỳ Connect → Login → Direct Send → Disconnect):**
  - Open FDs: `67` → `67` (**Delta: `0 FDs`**).
  - RSS: `5.376 KiB` → `6.168 KiB` (**Delta: `+792 KiB`**).
- **T59 (50 clients đồng thời, 500 tin nhắn E2E):**
  - Thời gian: **`45.82 ms`**, thông lượng **`10.913,3 msg/s`**.
  - Độ trễ: `p50 = 0.089 ms` | `p95 = 0.107 ms` | `p99 = 0.131 ms` | `Max = 0.194 ms`.

### 2. System Load & Stress Test (`test_system_load`, tiến trình `chat-server` thật)

| Kịch bản | Kết quả (Standard) |
|---|---|
| **Load 1 — Connection Cap (100 conn + 16 overflow)** | Burst handshake `1 ms`, 16 overflow bị từ chối đúng, 200 pings `p50=0.421 ms` / `p95=0.583 ms` |
| **Load 2 — 50 clients, 500 DM E2E** | `500/500 (dups=0)` trong `153 ms` (**`3.268,0 msg/s`**), E2E push `p50=10.969 ms` / `p95=12.118 ms` |
| **Load 3 — Nhóm 50 thành viên, fan-out 980 events** | `980/980 (dups=0)` trong `86 ms` (**`11.395,3 events/s`**), E2E `p95=14.169 ms` |
| **Load 4 — Slow reader backpressure + 20 healthy chatters** | Slow reader nhận đủ `50/50` frames (`3.200 B`, `dups=0`), healthy pings `p95=4.936 ms`, **Delta FDs = `+0`**, SQLite integrity PASS |
| **Load 5 — Offline backlog 250 tin + restart server** | Drain `250/250` (`direct=150`, `group=100`, `dups=0`) trong `172 ms`, background ping `p95=0.814 ms` |
| **Load 6 — Auth contention (8 login Argon2id đồng thời)** | 8 login xong trong `248 ms`, ping hồi phục ngay về `p95=1.176 ms` |

*Trên bản `test-system-load-sanitize` (ASan + UBSan): **6/6 PASS** (`10.135 ms`, **Delta FDs = `+0`**).*

---

## Bảng đối chiếu 17 tiêu chí chấm điểm (R01–R17 — 20/20 điểm)

| Tiêu chí | Điểm | Yêu cầu | File chứng minh | Demo | Trạng thái |
|:---:|:---:|---|---|:---:|:---:|
| **R01** | 1 | Xử lý truyền dòng TCP (length-prefix 4 byte, ghép/tách mảnh, partial send) | `src/shared/frame.c`, `src/server/net/connection.c` | D01 | ĐẠT |
| **R02** | 2 | Cơ chế I/O server: non-blocking `poll()`, backpressure 256 KiB / 1 MiB, timeout 10s/60s, rate limit | `src/server/main.c`, `src/server/net/listener.c`, `src/server/core/rate_limit.c` | D02 | ĐẠT |
| **R03** | 2 | Đăng ký & quản lý tài khoản (validate, Argon2id, SQLite bền vững) | `src/server/services/auth.c`, `src/server/services/password.c`, `src/server/repos/user_repo.c` | D03 | ĐẠT |
| **R04** | 2 | Đăng nhập & quản lý phiên (chống timing attack, 1 phiên/user, logout, auth gate) | `src/server/services/auth.c`, `src/server/core/session.c`, `src/server/core/router.c` | D04 | ĐẠT |
| **R05** | 1 | Gửi lời mời kết bạn (chặn tự mời, trùng lặp, mời chéo) | `src/server/services/friends.c`, `src/server/repos/friend_repo.c` | D05 | ĐẠT |
| **R06** | 1 | Chấp nhận / từ chối lời mời kết bạn (atomic canonical pair) | `src/server/services/friends.c`, `src/server/repos/friend_repo.c` | D05 | ĐẠT |
| **R07** | 1 | Hủy kết bạn (atomic, giữ lịch sử tin nhắn) | `src/server/services/friends.c`, `src/server/repos/friend_repo.c` | D05 | ĐẠT |
| **R08** | 1 | Lấy danh sách bạn bè & trạng thái online/offline + `presence.changed` | `src/server/services/friends.c`, `src/server/core/router.c` | D06 | ĐẠT |
| **R09** | 1 | Gửi/nhận tin nhắn 1-1 (UTF-8, idempotent, push & ACK) | `src/server/services/messages.c`, `src/server/repos/message_repo.c` | D07 | ĐẠT |
| **R10** | 1 | Ngắt kết nối (dọn phiên EOF/reset/timeout/logout, `last_seen_at`, `/back`) | `src/server/net/connection.c`, `src/client/transport.c` | D04, D06 | ĐẠT |
| **R11** | 1 | Tạo nhóm chat (`public`/`private`, gắn owner atomic) | `src/server/services/groups.c`, `src/server/repos/group_repo.c` | D09 | ĐẠT |
| **R12** | 1 | Thêm/mời người dùng vào nhóm (theo quyền, trần 50, accept/reject) | `src/server/services/groups.c`, `src/server/repos/group_repo.c` | D09 | ĐẠT |
| **R13** | 1 | Xóa người dùng khỏi nhóm (chỉ owner, push `group.member.changed`) | `src/server/services/groups.c`, `src/server/core/router.c` | D10 | ĐẠT |
| **R14** | 1 | Rời nhóm / chuyển quyền / đóng nhóm logic khi owner rời | `src/server/services/groups.c`, `src/server/core/router.c` | D10 | ĐẠT |
| **R15** | 1 | Gửi/nhận tin nhóm (snapshot thành viên lúc commit, fan-out & receipt) | `src/server/services/groups.c`, `src/server/repos/message_repo.c` | D11 | ĐẠT |
| **R16** | 1 | Tin nhắn offline (in-flight 32 slots, round-robin replay DM/Group, retry 15s, phục hồi sau restart) | `src/server/core/delivery.c`, `src/server/core/delivery_scheduler.c` | D08, D11 | ĐẠT |
| **R17** | 1 | Ghi log hoạt động (audit DB & File Logger xoay vòng 5 MiB, redact bí mật, chống log forging) | `src/server/logging/logger.c`, `src/server/repos/activity_repo.c` | D12 | ĐẠT |

---

## Cấu trúc thư mục

```text
├── Makefile                 # all, server, client, gui, web, test, test-sanitize, test-load, coverage, demo, clean
├── README.md                # Hướng dẫn biên dịch, chạy, kiểm thử và đối chiếu yêu cầu
├── scripts/
│   ├── run_demo.sh          # Chạy 12 kịch bản demo D01–D12 (Standard + ASan/UBSan)
│   ├── run_web.sh           # Khởi chạy nhanh chat-server + Web GUI gateway
│   └── run_coverage.sh      # Đo line coverage src/ bằng gcc --coverage + gcov
├── src/
│   ├── shared/              # buffer, frame, protocol, limits
│   ├── server/              # main, net, core (incl. rate_limit), db, repos, services, logging
│   ├── client/              # Interactive CLI client (main, transport)
│   └── client_gui/          # Desktop GUI client (GTK3 + WebKit2GTK + libnotify)
├── web/                     # Bonus Web GUI (HTML/CSS/JS + gateway.py stdlib)
└── tests/
    └── unit/                # 40 test suites (38 unit/integration + demo + system_load)
```
