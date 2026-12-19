/* ==========================================================================
   PulseChat Web — WebSocket-backed PulseBridge (100% compatible with Desktop UI)
   ========================================================================== */
(function () {
  "use strict";

  const MAX_IN_FLIGHT = 6;
  const REQUEST_TIMEOUT_MS = 5000;
  const BACKOFF_STEPS_SEC = [2, 4, 8, 12, 15];
  const STORE_PREFIX = "pulsechat_web:";

  let ws = null;
  let nextRequestId = 1;
  let connState = "disconnected"; /* connecting | connected | disconnected | reconnecting | error */
  let currentHost = window.location.hostname || "127.0.0.1";
  let currentPort = 5555;
  let lastReason = "";
  let rttMs = null;

  let manualDisconnect = false;
  let autoReconnectEnabled = true;
  let reconnectAttempt = 0;
  let reconnectTimer = null;
  let reconnectCountdownSec = 0;
  let pingInterval = null;

  const inFlight = new Map(); /* request_id -> { resolve, reject, timer, type } */
  const sendQueue = [];       /* { type, data, secret, resolve, reject } */

  const pendingAckMap = new Map(); /* "scope:id" -> { scope, message_id } */
  let ackFlushTimer = null;

  const listeners = {
    boot: [],
    state: [],
    event: [],
    rtt: []
  };

  function emit(topic, payload) {
    const arr = listeners[topic];
    if (!arr) return;
    for (let i = 0; i < arr.length; i++) {
      try {
        arr[i](payload);
      } catch (err) {
        console.error("PulseBridge listener error:", topic, err);
      }
    }
  }

  function clearReconnectTimer() {
    if (reconnectTimer) {
      clearInterval(reconnectTimer);
      reconnectTimer = null;
    }
    reconnectCountdownSec = 0;
  }

  function stopPingLoop() {
    if (pingInterval) {
      clearInterval(pingInterval);
      pingInterval = null;
    }
  }

  function failAllPendingRequests(reasonText) {
    inFlight.forEach(function (entry) {
      clearTimeout(entry.timer);
      entry.reject({ code: "DISCONNECTED", message: reasonText });
    });
    inFlight.clear();
    while (sendQueue.length > 0) {
      const q = sendQueue.shift();
      q.reject({ code: "DISCONNECTED", message: reasonText });
    }
  }

  function wsSendJson(obj) {
    if (!ws || ws.readyState !== WebSocket.OPEN) {
      return false;
    }
    try {
      ws.send(JSON.stringify(obj));
      return true;
    } catch (err) {
      return false;
    }
  }

  function startPingLoop() {
    stopPingLoop();
    const doPing = function () {
      if (connState !== "connected") return;
      const t0 = performance.now();
      request("system.ping", {})
        .then(function () {
          rttMs = Math.max(1, Math.round(performance.now() - t0));
          emit("rtt", rttMs);
        })
        .catch(function () {});
    };
    setTimeout(doPing, 400);
    pingInterval = setInterval(doPing, 15000);
  }

  function scheduleAutoReconnect(reasonText) {
    clearReconnectTimer();
    const delaySec = BACKOFF_STEPS_SEC[Math.min(reconnectAttempt, BACKOFF_STEPS_SEC.length - 1)];
    reconnectAttempt++;
    reconnectCountdownSec = delaySec;
    connState = "reconnecting";
    lastReason = reasonText || "Mất kết nối tới máy chủ.";

    emit("state", {
      state: "reconnecting",
      host: currentHost,
      port: currentPort,
      retryInSec: reconnectCountdownSec,
      reason: lastReason
    });

    reconnectTimer = setInterval(function () {
      reconnectCountdownSec--;
      if (reconnectCountdownSec <= 0) {
        clearReconnectTimer();
        if (!manualDisconnect && autoReconnectEnabled) {
          connect(currentHost, currentPort);
        }
      } else {
        emit("state", {
          state: "reconnecting",
          host: currentHost,
          port: currentPort,
          retryInSec: reconnectCountdownSec,
          reason: lastReason
        });
      }
    }, 1000);
  }

  function pumpSendQueue() {
    while (connState === "connected" && inFlight.size < MAX_IN_FLIGHT && sendQueue.length > 0) {
      const item = sendQueue.shift();
      const rid = String(nextRequestId++);
      const timer = setTimeout(function () {
        if (inFlight.has(rid)) {
          inFlight.delete(rid);
          item.reject({
            code: "TIMEOUT",
            message: "Yêu cầu quá thời gian chờ phản hồi từ máy chủ (5 giây)."
          });
          pumpSendQueue();
        }
      }, REQUEST_TIMEOUT_MS);

      inFlight.set(rid, {
        resolve: item.resolve,
        reject: item.reject,
        timer: timer,
        type: item.type
      });

      const ok = wsSendJson({
        v: 1,
        kind: "request",
        type: item.type,
        request_id: rid,
        data: item.data
      });
      if (!ok) {
        clearTimeout(timer);
        inFlight.delete(rid);
        item.reject({ code: "SEND_ERROR", message: "Không thể gửi yêu cầu qua WebSocket." });
      }
    }
  }

  function request(type, data, opts) {
    const options = opts || {};
    return new Promise(function (resolve, reject) {
      if (connState !== "connected") {
        reject({
          code: "DISCONNECTED",
          message: "Chưa kết nối tới máy chủ TCP."
        });
        return;
      }
      sendQueue.push({
        type: type,
        data: data || {},
        secret: Boolean(options.secret),
        resolve: resolve,
        reject: reject
      });
      pumpSendQueue();
    });
  }

  function flushDeliveryAcks() {
    ackFlushTimer = null;
    if (connState !== "connected" || pendingAckMap.size === 0) return;

    const batch = [];
    pendingAckMap.forEach(function (val, key) {
      if (batch.length < 32) {
        batch.push(val);
        pendingAckMap.delete(key);
      }
    });

    if (batch.length > 0) {
      request("delivery.ack", { messages: batch }).catch(function () {});
    }
    if (pendingAckMap.size > 0) {
      ackFlushTimer = setTimeout(flushDeliveryAcks, 60);
    }
  }

  function queueDeliveryAck(scope, messageId) {
    const sid = String(messageId || "");
    if (!sid || (scope !== "direct" && scope !== "group")) return;
    pendingAckMap.set(scope + ":" + sid, { scope: scope, message_id: sid });
    if (pendingAckMap.size >= 32) {
      if (ackFlushTimer) {
        clearTimeout(ackFlushTimer);
        ackFlushTimer = null;
      }
      flushDeliveryAcks();
    } else if (!ackFlushTimer) {
      ackFlushTimer = setTimeout(flushDeliveryAcks, 60);
    }
  }

  function closeSocketOnly() {
    if (ws) {
      const old = ws;
      ws = null;
      old.onopen = null;
      old.onmessage = null;
      old.onerror = null;
      old.onclose = null;
      try {
        old.close();
      } catch (err) {}
    }
  }

  function connect(host, port) {
    manualDisconnect = false;
    clearReconnectTimer();
    stopPingLoop();
    closeSocketOnly();

    if (host) currentHost = String(host).trim();
    if (port) currentPort = Number(port);

    connState = "connecting";
    emit("state", {
      state: "connecting",
      host: currentHost,
      port: currentPort,
      reason: "Đang kết nối tới gateway..."
    });

    const proto = window.location.protocol === "https:" ? "wss://" : "ws://";
    const wsUrl = proto + window.location.host + "/ws";
    let sock = null;
    try {
      sock = new WebSocket(wsUrl);
    } catch (err) {
      scheduleAutoReconnect("Không thể khởi tạo WebSocket.");
      return;
    }
    ws = sock;

    sock.onmessage = function (event) {
      let pkt = null;
      try {
        pkt = JSON.parse(event.data);
      } catch (err) {
        return;
      }
      if (!pkt || typeof pkt !== "object") return;

      if (pkt.kind === "event" && pkt.type === "connection.ready") {
        clearReconnectTimer();
        nextRequestId = 1;
        reconnectAttempt = 0;
        connState = "connected";
        lastReason = "";
        emit("state", {
          state: "connected",
          host: currentHost,
          port: currentPort,
          ready: pkt.data || null,
          reason: ""
        });
        startPingLoop();
        pumpSendQueue();
        return;
      }

      if (pkt.kind === "event" && pkt.type === "heartbeat.ping" && pkt.data && pkt.data.nonce) {
        wsSendJson({
          v: 1,
          kind: "control",
          type: "heartbeat.pong",
          data: { nonce: pkt.data.nonce }
        });
        return;
      }

      if (pkt.kind === "event" && pkt.type === "protocol.error" && pkt.data && pkt.data.code === "BACKEND_UNAVAILABLE") {
        lastReason = pkt.data.message || "Không thể kết nối tới C TCP Server.";
        closeSocketOnly();
        stopPingLoop();
        rttMs = null;
        failAllPendingRequests(lastReason);
        if (!manualDisconnect && autoReconnectEnabled) {
          scheduleAutoReconnect(lastReason);
        } else {
          connState = "error";
          emit("state", {
            state: "error",
            host: currentHost,
            port: currentPort,
            reason: lastReason
          });
        }
        return;
      }

      if (pkt.kind === "response" && pkt.request_id) {
        const entry = inFlight.get(String(pkt.request_id));
        if (entry) {
          clearTimeout(entry.timer);
          inFlight.delete(String(pkt.request_id));
          if (pkt.ok) {
            entry.resolve(pkt.data || {});
          } else {
            entry.reject(pkt.error || { code: "UNKNOWN", message: "Yêu cầu thất bại." });
          }
          pumpSendQueue();
        }
        return;
      }

      if (pkt.kind === "event") {
        emit("event", pkt);
      }
    };

    sock.onerror = function () {
      /* onclose sẽ xử lý reconnect */
    };

    sock.onclose = function () {
      if (ws !== sock) return;
      ws = null;
      stopPingLoop();
      rttMs = null;
      const reason = lastReason || "Mất kết nối tới máy chủ.";
      failAllPendingRequests(reason);

      if (!manualDisconnect && autoReconnectEnabled) {
        scheduleAutoReconnect(reason);
      } else {
        connState = "disconnected";
        emit("state", {
          state: "disconnected",
          host: currentHost,
          port: currentPort,
          reason: reason
        });
      }
    };
  }

  function disconnect() {
    manualDisconnect = true;
    clearReconnectTimer();
    stopPingLoop();
    failAllPendingRequests("Đã ngắt kết nối.");
    closeSocketOnly();
    connState = "disconnected";
    emit("state", {
      state: "disconnected",
      host: currentHost,
      port: currentPort,
      reason: "Đã ngắt kết nối."
    });
  }

  function readStoreSync(key) {
    try {
      const raw = window.localStorage.getItem(STORE_PREFIX + String(key));
      return raw ? JSON.parse(raw) : null;
    } catch (err) {
      return null;
    }
  }

  window.PulseBridge = {
    on: function (topic, fn) {
      if (listeners[topic]) listeners[topic].push(fn);
    },
    uiReady: function () {
      emit("boot", {
        default_host: window.location.hostname || "127.0.0.1",
        default_port: 5555,
        settings: readStoreSync("settings")
      });
    },
    connect: connect,
    disconnect: disconnect,
    request: request,
    queueDeliveryAck: queueDeliveryAck,
    setAutoReconnect: function (flag) {
      autoReconnectEnabled = Boolean(flag);
      if (!autoReconnectEnabled) clearReconnectTimer();
    },
    getState: function () {
      return {
        state: connState,
        host: currentHost,
        port: currentPort,
        reason: lastReason,
        rttMs: rttMs,
        retryInSec: reconnectCountdownSec
      };
    },
    setTitle: function (title) {
      document.title = String(title || "PulseChat");
    },
    notifyDesktop: function (title, body, force) {
      if (!("Notification" in window)) return;
      if (!force && document.hasFocus()) return;
      if (Notification.permission === "granted") {
        try {
          new Notification(String(title || "PulseChat"), { body: String(body || "") });
        } catch (err) {}
      }
    },
    saveStore: function (key, data) {
      try {
        window.localStorage.setItem(STORE_PREFIX + String(key), JSON.stringify(data));
      } catch (err) {}
    },
    loadStore: function (key) {
      return Promise.resolve(readStoreSync(key));
    }
  };
})();
