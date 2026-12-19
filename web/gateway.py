#!/usr/bin/env python3
"""
TCP Chat Application — Web Gateway Bridge
Cung cấp HTTP Static Web Server và WebSocket ↔ TCP 4-byte Length-Prefix Bridge
Zero external dependencies — chạy trực tiếp bằng Python 3 standard library.
"""

import sys
import os
import socket
import struct
import select
import hashlib
import base64
import json
from urllib.parse import urlparse
from http.server import ThreadingHTTPServer, SimpleHTTPRequestHandler

TCP_SERVER_HOST = "127.0.0.1"
TCP_SERVER_PORT = 5555
HTTP_PORT = 8080
WEB_DIR = os.path.dirname(os.path.abspath(__file__))
DESKTOP_UI_DIR = os.path.normpath(os.path.join(WEB_DIR, "..", "src", "client_gui", "ui"))
WS_BRIDGE_PATH = os.path.join(WEB_DIR, "ws_bridge.js")

MAGIC_WS_GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"

def encode_ws_frame(payload_bytes, opcode=1):
    """Đóng gói dữ liệu payload_bytes vào WebSocket frame (RFC 6455) không mask từ server gửi tới client."""
    length = len(payload_bytes)
    header = bytearray()
    header.append(0x80 | (opcode & 0x0F)) # FIN=1, Opcode
    if length <= 125:
        header.append(length)
    elif length <= 65535:
        header.append(126)
        header.extend(struct.pack("!H", length))
    else:
        header.append(127)
        header.extend(struct.pack("!Q", length))
    return bytes(header) + payload_bytes

def decode_ws_frames(buffer):
    """Giải mã các WebSocket frame từ client trong buffer. Trả về danh sách (payload, opcode) và số byte đã consume."""
    frames = []
    offset = 0
    buf_len = len(buffer)
    while offset < buf_len:
        if buf_len - offset < 2:
            break
        b1 = buffer[offset]
        b2 = buffer[offset + 1]
        fin = (b1 & 0x80) != 0
        opcode = b1 & 0x0F
        has_mask = (b2 & 0x80) != 0
        payload_len = b2 & 0x7F

        header_len = 2
        if payload_len == 126:
            if buf_len - offset < 4:
                break
            payload_len = struct.unpack("!H", buffer[offset + 2:offset + 4])[0]
            header_len = 4
        elif payload_len == 127:
            if buf_len - offset < 10:
                break
            payload_len = struct.unpack("!Q", buffer[offset + 2:offset + 10])[0]
            header_len = 10

        mask_len = 4 if has_mask else 0
        total_frame_len = header_len + mask_len + payload_len
        if buf_len - offset < total_frame_len:
            break

        mask_bytes = buffer[offset + header_len:offset + header_len + mask_len] if has_mask else b""
        raw_payload = buffer[offset + header_len + mask_len:offset + total_frame_len]

        if has_mask:
            unmasked = bytearray(payload_len)
            for i in range(payload_len):
                unmasked[i] = raw_payload[i] ^ mask_bytes[i % 4]
            frames.append((bytes(unmasked), opcode))
        else:
            frames.append((raw_payload, opcode))

        offset += total_frame_len

    return frames, offset

def handle_bridge_connection(ws_sock):
    """Cầu nối hai chiều giữa WebSocket client và C TCP Server."""
    tcp_sock = None
    try:
        tcp_sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        tcp_sock.connect((TCP_SERVER_HOST, TCP_SERVER_PORT))
    except Exception as e:
        print(f" [Gateway] LỖI: Không thể kết nối tới backend C TCP Server tại {TCP_SERVER_HOST}:{TCP_SERVER_PORT}! ({e})")
        err_msg = json.dumps({
            "v": 1,
            "kind": "event",
            "type": "protocol.error",
            "data": {
                "code": "BACKEND_UNAVAILABLE",
                "message": f"Không thể kết nối tới C TCP Server tại {TCP_SERVER_HOST}:{TCP_SERVER_PORT}. Vui lòng chạy ./bin/chat-server."
            }
        })
        try:
            ws_sock.sendall(encode_ws_frame(err_msg.encode("utf-8"), opcode=1))
        except Exception:
            pass
        return

    try:
        ws_sock.setblocking(False)
        tcp_sock.setblocking(False)

        ws_buf = bytearray()
        tcp_buf = bytearray()

        running = True
        while running:
            rlist, _, xlist = select.select([ws_sock, tcp_sock], [], [ws_sock, tcp_sock], 1.0)
            if xlist:
                break

            # 1. Đọc từ WebSocket -> chuyển tiếp sang C TCP Server
            if ws_sock in rlist:
                try:
                    data = ws_sock.recv(65536)
                except (BlockingIOError, InterruptedError):
                    data = b""
                if not data:
                    break
                ws_buf.extend(data)
                frames, consumed = decode_ws_frames(ws_buf)
                if consumed > 0:
                    del ws_buf[:consumed]

                for payload, opcode in frames:
                    if opcode == 8: # Close frame
                        running = False
                        break
                    elif opcode == 9: # Ping
                        ws_sock.sendall(encode_ws_frame(payload, opcode=10)) # Pong
                    elif opcode == 1: # Text (JSON)
                        # Đóng gói 4 byte big-endian length prefix vào TCP
                        length = len(payload)
                        frame_header = struct.pack("!I", length)
                        tcp_sock.sendall(frame_header + payload)

            # 2. Đọc từ C TCP Server -> chuyển tiếp sang WebSocket
            if tcp_sock in rlist:
                try:
                    data = tcp_sock.recv(65536)
                except (BlockingIOError, InterruptedError):
                    data = b""
                if not data:
                    break
                tcp_buf.extend(data)

                # Bóc tách 4 byte length-prefix
                while len(tcp_buf) >= 4:
                    length = struct.unpack("!I", tcp_buf[:4])[0]
                    if len(tcp_buf) < 4 + length:
                        break # Chờ nhận đủ body
                    body = tcp_buf[4:4 + length]
                    del tcp_buf[:4 + length]

                    # Gửi frame WebSocket text về cho trình duyệt
                    ws_frame = encode_ws_frame(body, opcode=1)
                    ws_sock.sendall(ws_frame)

    except Exception:
        pass
    finally:
        if tcp_sock:
            try:
                tcp_sock.close()
            except Exception:
                pass
        try:
            ws_sock.close()
        except Exception:
            pass

class GatewayHandler(SimpleHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def __init__(self, *args, **kwargs):
        self._is_ws_upgrade = False
        serve_dir = DESKTOP_UI_DIR if os.path.isdir(DESKTOP_UI_DIR) else WEB_DIR
        super().__init__(*args, directory=serve_dir, **kwargs)

    def end_headers(self):
        if not getattr(self, "_is_ws_upgrade", False):
            self.send_header("Cache-Control", "no-cache, no-store, must-revalidate")
            self.send_header("Pragma", "no-cache")
            self.send_header("Expires", "0")
        super().end_headers()

    def do_GET(self):
        # Kiểm tra yêu cầu WebSocket Upgrade
        upgrade = self.headers.get("Upgrade", "")
        if upgrade.lower() == "websocket":
            self._is_ws_upgrade = True
            sec_key = self.headers.get("Sec-WebSocket-Key", "")
            if not sec_key:
                self.send_error(400, "Missing Sec-WebSocket-Key")
                return

            # Tính toán Sec-WebSocket-Accept
            accept_src = (sec_key + MAGIC_WS_GUID).encode("utf-8")
            accept_val = base64.b64encode(hashlib.sha1(accept_src).digest()).decode("ascii")

            # Gửi chính xác RFC 6455 WebSocket Handshake (bắt buộc HTTP/1.1)
            handshake = (
                "HTTP/1.1 101 Switching Protocols\r\n"
                "Upgrade: websocket\r\n"
                "Connection: Upgrade\r\n"
                f"Sec-WebSocket-Accept: {accept_val}\r\n"
                "\r\n"
            ).encode("utf-8")
            self.wfile.write(handshake)
            self.wfile.flush()

            # Đặt cờ ngắt để SimpleHTTPRequestHandler không cố đọc tiếp HTTP request
            self.close_connection = True

            # Thực thi bridge WebSocket trực tiếp trên luồng này
            handle_bridge_connection(self.request)
            return

        req_path = urlparse(self.path).path
        # Phục vụ WebSocket bridge thay thế native WebKit2GTK bridge.js để Web GUI dùng chung 100% UI Desktop
        if req_path == "/js/bridge.js" and os.path.isfile(WS_BRIDGE_PATH):
            with open(WS_BRIDGE_PATH, "rb") as f:
                data = f.read()
            self.send_response(200)
            self.send_header("Content-Type", "application/javascript; charset=utf-8")
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)
            return

        if req_path == "/" or req_path == "":
            self.path = "/index.html"
        return super().do_GET()

    def log_message(self, format, *args):
        # Giữ terminal gọn gàng
        if "101 Switching Protocols" in (format % args):
            sys.stdout.write(f" [Gateway] Trình duyệt đã kết nối WebSocket: {args[0]}\n")
            sys.stdout.flush()

def main():
    print("=" * 65)
    print("   TCP CHAT APPLICATION — WEB GATEWAY BRIDGE")
    print("=" * 65)
    print(f" • Web UI URL : http://localhost:{HTTP_PORT}")
    print(f" • TCP Backend: {TCP_SERVER_HOST}:{TCP_SERVER_PORT}")
    print(" Đang lắng nghe kết nối... (Nhấn Ctrl+C để dừng)")
    print("-" * 65)

    server = ThreadingHTTPServer(("0.0.0.0", HTTP_PORT), GatewayHandler)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        print("\n[Gateway] Đang dừng...")
        server.server_close()

if __name__ == "__main__":
    main()
