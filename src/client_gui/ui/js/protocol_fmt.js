/* ==========================================================================
   PulseChat — Protocol v1 Formatting, Rich Text, Avatar Colors & Compact Files
   ========================================================================== */
(function () {
  "use strict";

  const textEncoder = new TextEncoder();
  const MAX_WIRE_TEXT_BYTES = 4096;

  const ERROR_MESSAGES_VI = {
    INVALID_JSON: "Dữ liệu gửi đi không đúng định dạng JSON chuẩn.",
    INVALID_REQUEST: "Yêu cầu không hợp lệ theo giao thức máy chủ.",
    UNSUPPORTED_VERSION: "Phiên bản giao thức không tương thích (cần v1).",
    UNKNOWN_TYPE: "Máy chủ chưa hỗ trợ thao tác này.",
    VALIDATION_ERROR: "Thông tin nhập chưa hợp lệ. Vui lòng kiểm tra lại các trường.",
    AUTH_REQUIRED: "Phiên đăng nhập đã hết hiệu lực. Vui lòng đăng nhập lại.",
    ALREADY_AUTHENTICATED: "Tài khoản đã được xác thực trên kết nối hiện tại.",
    USERNAME_TAKEN: "Tên người dùng này đã có người đăng ký. Hãy chọn tên khác.",
    AUTH_FAILED: "Tên đăng nhập hoặc mật khẩu không chính xác.",
    ALREADY_ONLINE: "Tài khoản này đang đăng nhập ở một cửa sổ khác.",
    NOT_FOUND: "Không tìm thấy người dùng, nhóm hoặc dữ liệu yêu cầu.",
    FORBIDDEN: "Bạn không có quyền thực hiện thao tác này.",
    CONFLICT: "Trạng thái đã thay đổi hoặc lời mời/quan hệ này đã tồn tại.",
    GROUP_CLOSED: "Nhóm này đã được đóng bởi chủ nhóm, chỉ có thể xem lại tin cũ.",
    LIMIT_EXCEEDED: "Đã chạm giới hạn cho phép (ví dụ nhóm tối đa 50 thành viên).",
    IDEMPOTENCY_CONFLICT: "Xung đột mã định danh tin nhắn, vui lòng gửi lại như tin mới.",
    REQUEST_ID_REUSED: "Mã yêu cầu bị trùng trên kết nối, vui lòng thử lại.",
    REQUEST_ID_EXPIRED: "Yêu cầu trước đã hết hạn bộ nhớ đệm trên máy chủ.",
    RATE_LIMITED: "Bạn thao tác quá nhanh. Vui lòng chờ giây lát rồi thử lại.",
    TEMPORARY_UNAVAILABLE: "Máy chủ đang bận xử lý, vui lòng thử lại sau ít giây.",
    STORAGE_ERROR: "Máy chủ gặp sự cố lưu trữ tạm thời.",
    INTERNAL_ERROR: "Máy chủ gặp lỗi nội bộ. Vui lòng thử lại sau."
  };

  /* Bảng màu Avatar & Tên người dùng tất định theo hash chuỗi (WCAG AA) */
  const AVATAR_PALETTES = [
    { bg: "#4f46e5", darkName: "#a5b4fc", lightName: "#4338ca" },
    { bg: "#0284c7", darkName: "#7dd3fc", lightName: "#0369a1" },
    { bg: "#059669", darkName: "#6ee7b7", lightName: "#047857" },
    { bg: "#d97706", darkName: "#fcd34d", lightName: "#b45309" },
    { bg: "#e11d48", darkName: "#fda4af", lightName: "#be123c" },
    { bg: "#7c3aed", darkName: "#c4b5fd", lightName: "#6d28d9" },
    { bg: "#0d9488", darkName: "#5eead4", lightName: "#0f766e" },
    { bg: "#db2777", darkName: "#f9a8d4", lightName: "#be185d" }
  ];

  function hashString(str) {
    const s = String(str || "user").toLowerCase();
    let h = 2166136261;
    for (let i = 0; i < s.length; i++) {
      h ^= s.charCodeAt(i);
      h = Math.imul(h, 16777619);
    }
    return h >>> 0;
  }

  function paletteFor(name) {
    return AVATAR_PALETTES[hashString(name) % AVATAR_PALETTES.length];
  }

  function initialsFor(name) {
    const clean = String(name || "?").trim();
    if (!clean) return "?";
    const parts = clean.split(/[\s_-]+/).filter(Boolean);
    if (parts.length >= 2) {
      return (parts[0][0] + parts[1][0]).toUpperCase();
    }
    return clean.slice(0, 2).toUpperCase();
  }

  function utf8ByteLength(str) {
    return textEncoder.encode(String(str || "")).length;
  }

  function escapeHtml(str) {
    return String(str == null ? "" : str)
      .replace(/&/g, "&amp;")
      .replace(/</g, "&lt;")
      .replace(/>/g, "&gt;")
      .replace(/"/g, "&quot;")
      .replace(/'/g, "&#39;");
  }

  function generateClientMsgId() {
    const bytes = new Uint8Array(16);
    if (window.crypto && window.crypto.getRandomValues) {
      window.crypto.getRandomValues(bytes);
    } else {
      for (let i = 0; i < 16; i++) bytes[i] = Math.floor(Math.random() * 256);
    }
    let hex = "";
    for (let i = 0; i < 16; i++) {
      hex += bytes[i].toString(16).padStart(2, "0");
    }
    return hex;
  }

  function friendlyError(errObj) {
    if (!errObj) return "Đã xảy ra lỗi không xác định.";
    const code = errObj.code || "";
    if (code === "RATE_LIMITED" && errObj.retry_after_ms) {
      const sec = Math.max(1, Math.ceil(errObj.retry_after_ms / 1000));
      return "Bạn gửi quá nhanh. Vui lòng thử lại sau " + sec + " giây.";
    }
    if (ERROR_MESSAGES_VI[code]) {
      return ERROR_MESSAGES_VI[code];
    }
    if (errObj.message && typeof errObj.message === "string") {
      return errObj.message;
    }
    return "Không thể hoàn tất yêu cầu (" + (code || "UNKNOWN") + ").";
  }

  function validateUsername(raw) {
    const norm = String(raw || "").trim().toLowerCase();
    if (norm.length < 3 || norm.length > 32) {
      return { ok: false, value: norm, error: "Tên người dùng cần từ 3 đến 32 ký tự." };
    }
    if (!/^[a-z0-9_]+$/.test(norm)) {
      return { ok: false, value: norm, error: "Chỉ dùng chữ cái không dấu (a-z), chữ số (0-9) và dấu gạch dưới (_)." };
    }
    return { ok: true, value: norm, error: "" };
  }

  function validatePassword(raw) {
    const s = String(raw || "");
    const bytes = utf8ByteLength(s);
    if (bytes < 8) {
      return { ok: false, error: "Mật khẩu cần tối thiểu 8 byte (ký tự)." };
    }
    if (bytes > 128) {
      return { ok: false, error: "Mật khẩu không vượt quá 128 byte UTF-8." };
    }
    if (s.indexOf("\0") !== -1) {
      return { ok: false, error: "Mật khẩu chứa ký tự không hợp lệ." };
    }
    return { ok: true, error: "" };
  }

  function validateGroupName(raw) {
    const trimmed = String(raw || "").trim();
    const bytes = utf8ByteLength(trimmed);
    if (!trimmed || bytes < 1) {
      return { ok: false, value: trimmed, error: "Vui lòng nhập tên nhóm." };
    }
    if (bytes > 128) {
      return { ok: false, value: trimmed, error: "Tên nhóm không vượt quá 128 byte UTF-8." };
    }
    return { ok: true, value: trimmed, error: "" };
  }

  /* ========================================================================
     Compact Wire Codec (Reply + Inline Attachment <= 4096 UTF-8 bytes)
     Gracefully readable in CLI client while rich in Desktop GUI!
     ======================================================================== */
  function sanitizeControlChars(text) {
    /* Giao thức v1 chỉ cho phép \n và \t, cấm \r và các control ASCII khác */
    return String(text || "")
      .replace(/\r\n/g, "\n")
      .replace(/\r/g, "\n")
      .replace(/[\x00-\x08\x0B\x0C\x0E-\x1F\x7F]/g, "");
  }

  function encodeWireText(opts) {
    let parts = [];
    if (opts.reply && opts.reply.user) {
      const rObj = {
        id: String(opts.reply.id || ""),
        user: String(opts.reply.user || "").slice(0, 32),
        preview: sanitizeControlChars(opts.reply.preview || "").replace(/\n+/g, " ").slice(0, 90)
      };
      parts.push("@@reply" + JSON.stringify(rObj) + "@@");
    }
    if (opts.attachment && opts.attachment.data) {
      const fObj = {
        name: String(opts.attachment.name || "tep-dinh-kem").slice(0, 64),
        mime: String(opts.attachment.mime || "application/octet-stream").slice(0, 48),
        size: Number(opts.attachment.size || 0),
        data: String(opts.attachment.data)
      };
      parts.push("@@file" + JSON.stringify(fObj) + "@@");
    }
    const cleanBody = sanitizeControlChars(opts.text || "").trimEnd();
    if (cleanBody) {
      parts.push(cleanBody);
    } else if (parts.length > 0 && opts.attachment) {
      parts.push("[Tệp đính kèm: " + opts.attachment.name + "]");
    }
    const wire = parts.join("\n");
    const bytes = utf8ByteLength(wire);
    return {
      ok: bytes >= 1 && bytes <= MAX_WIRE_TEXT_BYTES,
      wire: wire,
      bytes: bytes,
      maxBytes: MAX_WIRE_TEXT_BYTES
    };
  }

  function decodeWireText(raw) {
    let rest = String(raw || "");
    let reply = null;
    let attachment = null;

    const replyMatch = rest.match(/^@@reply(\{[^\n]*?\})@@(?:\n|$)/);
    if (replyMatch) {
      try {
        reply = JSON.parse(replyMatch[1]);
        rest = rest.slice(replyMatch[0].length);
      } catch (_) {}
    }

    const fileMatch = rest.match(/^@@file(\{[^\n]*?\})@@(?:\n|$)/);
    if (fileMatch) {
      try {
        attachment = JSON.parse(fileMatch[1]);
        rest = rest.slice(fileMatch[0].length);
        if (attachment && rest === "[Tệp đính kèm: " + attachment.name + "]") {
          rest = "";
        }
      } catch (_) {}
    }

    return {
      reply: reply,
      attachment: attachment,
      text: rest
    };
  }

  function previewPlainText(raw) {
    const parsed = decodeWireText(raw);
    if (parsed.attachment && !parsed.text) {
      return "Đã gửi tệp: " + (parsed.attachment.name || "đính kèm");
    }
    if (parsed.attachment && parsed.text) {
      return "[" + parsed.attachment.name + "] " + parsed.text;
    }
    return parsed.text || "";
  }

  /* Nén ảnh nhỏ tự động hoặc đọc file nhỏ để nằm gọn trong giới hạn 4096 byte của Protocol v1 */
  function prepareAttachmentFile(file) {
    return new Promise(function (resolve, reject) {
      if (!file) {
        reject(new Error("Không tìm thấy tệp."));
        return;
      }
      if (file.type && file.type.indexOf("image/") === 0) {
        const reader = new FileReader();
        reader.onerror = function () {
          reject(new Error("Không thể đọc tệp ảnh đã chọn."));
        };
        reader.onload = function () {
          const img = new Image();
          img.onerror = function () {
            reject(new Error("Định dạng ảnh không hợp lệ."));
          };
          img.onload = function () {
            const dims = [160, 128, 96, 72];
            const qualities = [0.68, 0.52, 0.38];
            const mimes = ["image/webp", "image/jpeg"];

            for (let d = 0; d < dims.length; d++) {
              const maxSide = dims[d];
              let w = img.width || maxSide;
              let h = img.height || maxSide;
              if (w > maxSide || h > maxSide) {
                if (w >= h) {
                  h = Math.max(1, Math.round((h * maxSide) / w));
                  w = maxSide;
                } else {
                  w = Math.max(1, Math.round((w * maxSide) / h));
                  h = maxSide;
                }
              }
              const canvas = document.createElement("canvas");
              canvas.width = w;
              canvas.height = h;
              const ctx = canvas.getContext("2d");
              ctx.drawImage(img, 0, 0, w, h);

              for (let m = 0; m < mimes.length; m++) {
                for (let q = 0; q < qualities.length; q++) {
                  const dataUrl = canvas.toDataURL(mimes[m], qualities[q]);
                  if (dataUrl.length <= 3350) {
                    resolve({
                      name: file.name || "image.webp",
                      mime: mimes[m],
                      size: file.size || Math.round((dataUrl.length * 3) / 4),
                      data: dataUrl
                    });
                    return;
                  }
                }
              }
            }
            reject(new Error("Ảnh quá chi tiết so với giới hạn gói tin 4 KB của giao thức TCP v1."));
          };
          img.src = String(reader.result);
        };
        reader.readAsDataURL(file);
        return;
      }

      if (file.size > 2450) {
        reject(
          new Error(
            "Giao thức TCP v1 giới hạn mỗi tin nhắn tối đa 4.096 byte (~2,4 KB cho tệp nhị phân/văn bản). Vui lòng chọn tệp nhỏ hơn hoặc dán đoạn mã trực tiếp."
          )
        );
        return;
      }

      const reader = new FileReader();
      reader.onerror = function () {
        reject(new Error("Không thể đọc tệp đính kèm."));
      };
      reader.onload = function () {
        const dataUrl = String(reader.result || "");
        if (dataUrl.length > 3450) {
          reject(new Error("Tệp sau khi mã hóa vượt quá giới hạn 4.096 byte của giao thức TCP v1."));
          return;
        }
        resolve({
          name: file.name || "attachment.txt",
          mime: file.type || "application/octet-stream",
          size: file.size || 0,
          data: dataUrl
        });
      };
      reader.readAsDataURL(file);
    });
  }

  /* ========================================================================
     Rich Text Renderer (Escaped HTML + Code Blocks + Inline Code + Safe URLs)
     ======================================================================== */
  function linkifyAndInlineCode(segment) {
    const tokens = String(segment).split(/(`[^`\n]+`)/g);
    return tokens
      .map(function (tok) {
        if (tok.length >= 2 && tok.startsWith("`") && tok.endsWith("`")) {
          return '<code class="inline-code">' + escapeHtml(tok.slice(1, -1)) + "</code>";
        }
        const escaped = escapeHtml(tok);
        return escaped.replace(
          /\b(https?:\/\/[^\s<>"']+)/gi,
          function (url) {
            return '<a href="' + url + '" target="_blank" rel="noopener noreferrer">' + url + "</a>";
          }
        );
      })
      .join("");
  }

  function isJumboEmoji(text) {
    const trimmed = String(text || "").trim();
    if (!trimmed || trimmed.length > 14) return false;
    /* Chuỗi chỉ gồm 1-3 cụm emoji và khoảng trắng, không có chữ/số ASCII */
    if (/[a-zA-Z0-9\u00C0-\u1EF9]/.test(trimmed)) return false;
    const stripped = trimmed.replace(/\s+/g, "");
    try {
      const graphemes = Array.from(stripped);
      return graphemes.length >= 1 && graphemes.length <= 4 && /\p{Extended_Pictographic}/u.test(stripped);
    } catch (_) {
      return false;
    }
  }

  function renderRichTextHtml(text) {
    const raw = String(text || "");
    if (!raw) return "";

    const fenceRegex = /```([a-zA-Z0-9_+-]*)\n?([\s\S]*?)```/g;
    let out = "";
    let lastIndex = 0;
    let match;
    let hasCodeBlock = false;

    while ((match = fenceRegex.exec(raw)) !== null) {
      hasCodeBlock = true;
      if (match.index > lastIndex) {
        out += linkifyAndInlineCode(raw.slice(lastIndex, match.index));
      }
      const lang = match[1] ? escapeHtml(match[1]) : "code";
      const codeBody = match[2].replace(/\n$/, "");
      const encodedCode = encodeURIComponent(codeBody);
      out +=
        '<div class="code-block">' +
        '<div class="code-block-header"><span>' +
        lang +
        '</span><button type="button" class="code-copy-btn" data-copy-code="' +
        encodedCode +
        '">' +
        window.PulseIcons.svg("copy", "icon-sm") +
        "<span>Sao chép</span></button></div>" +
        "<pre><code>" +
        escapeHtml(codeBody) +
        "</code></pre></div>";
      lastIndex = fenceRegex.lastIndex;
    }

    if (lastIndex < raw.length) {
      out += linkifyAndInlineCode(raw.slice(lastIndex));
    }

    const jumbo = !hasCodeBlock && isJumboEmoji(raw);
    return '<div class="msg-text' + (jumbo ? " jumbo-emoji" : "") + '">' + out + "</div>";
  }

  function formatBytes(bytes) {
    const n = Number(bytes || 0);
    if (n < 1024) return n + " B";
    if (n < 1024 * 1024) return (n / 1024).toFixed(1) + " KB";
    return (n / (1024 * 1024)).toFixed(1) + " MB";
  }

  function formatTimeHHMM(ms) {
    if (!ms) return "";
    const d = new Date(Number(ms));
    if (isNaN(d.getTime())) return "";
    return d.toLocaleTimeString("vi-VN", { hour: "2-digit", minute: "2-digit", hour12: false });
  }

  function formatFullDateTime(ms) {
    if (!ms) return "";
    const d = new Date(Number(ms));
    if (isNaN(d.getTime())) return "";
    return d.toLocaleString("vi-VN", {
      hour: "2-digit",
      minute: "2-digit",
      second: "2-digit",
      day: "2-digit",
      month: "2-digit",
      year: "numeric",
      hour12: false
    });
  }

  function dayKey(ms) {
    const d = new Date(Number(ms || Date.now()));
    return d.getFullYear() + "-" + (d.getMonth() + 1) + "-" + d.getDate();
  }

  function formatDateDivider(ms) {
    const d = new Date(Number(ms || Date.now()));
    const now = new Date();
    const todayK = dayKey(now.getTime());
    const yest = new Date(now.getTime() - 86400000);
    const k = dayKey(d.getTime());
    if (k === todayK) return "Hôm nay";
    if (k === dayKey(yest.getTime())) return "Hôm qua";
    return "Ngày " + d.getDate() + " tháng " + (d.getMonth() + 1) + ", " + d.getFullYear();
  }

  window.PulseFmt = {
    MAX_WIRE_TEXT_BYTES: MAX_WIRE_TEXT_BYTES,
    paletteFor: paletteFor,
    initialsFor: initialsFor,
    utf8ByteLength: utf8ByteLength,
    escapeHtml: escapeHtml,
    generateClientMsgId: generateClientMsgId,
    friendlyError: friendlyError,
    validateUsername: validateUsername,
    validatePassword: validatePassword,
    validateGroupName: validateGroupName,
    encodeWireText: encodeWireText,
    decodeWireText: decodeWireText,
    previewPlainText: previewPlainText,
    prepareAttachmentFile: prepareAttachmentFile,
    renderRichTextHtml: renderRichTextHtml,
    formatBytes: formatBytes,
    formatTimeHHMM: formatTimeHHMM,
    formatFullDateTime: formatFullDateTime,
    dayKey: dayKey,
    formatDateDivider: formatDateDivider
  };
})();
