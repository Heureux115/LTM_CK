/* ==========================================================================
   PulseChat — Thread-Safe JS <-> C11 Bridge, Request Pipeline & Auto-ACK
   ========================================================================== */
(function () {
  "use strict";

  const MAX_IN_FLIGHT = 6;
  const REQUEST_TIMEOUT_MS = 5000;
  const BACKOFF_STEPS_SEC = [2, 4, 8, 12, 15];

  let nextRequestId = 1;
  let connState = "disconnected"; /* connecting | connected | disconnected | reconnecting | error */
  let currentHost = "127.0.0.1";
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
  const storeWaiters = new Map(); /* key -> [resolve] */

  /* Gom nhóm delivery.ack tối đa 32 tin trong cửa sổ 60ms để tiết kiệm quota */
  const pendingAckMap = new Map(); /* "scope:id" -> { scope, message_id } */
  let ackFlushTimer = null;

  const listeners = {
    boot: [],
    state: [],
    event: [],
    rtt: []
  };

  function emit(topic, payload) {
    const arr = listeners[topic] || [];
    for (let i = 0; i < arr.length; i++) {
      try {
        arr[i](payload);
      } catch (err) {
        console.error("[Bridge listener error]", err);
      }
    }
  }

  function postNative(obj) {
    if (
      window.webkit &&
      window.webkit.messageHandlers &&
      window.webkit.messageHandlers.chatBridge
    ) {
      window.webkit.messageHandlers.chatBridge.postMessage(JSON.stringify(obj));
      return true;
    }
    return false;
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

  function startPingLoop() {
    stopPingLoop();
    measurePing();
    pingInterval = setInterval(function () {
      if (connState === "connected" && inFlight.size < MAX_IN_FLIGHT) {
        measurePing();
      }
    }, 20000);
  }

  function measurePing() {
    if (connState !== "connected") return;
    const t0 = performance.now();
    request("system.ping", {})
      .then(function () {
        rttMs = Math.max(1, Math.round(performance.now() - t0));
        emit("rtt", rttMs);
      })
      .catch(function () {});
  }

  function failAllPendingRequests(reasonVi) {
    while (sendQueue.length > 0) {
      const item = sendQueue.shift();
      item.reject({ code: "DISCONNECTED", message: reasonVi || "Kết nối đã đóng." });
    }
    inFlight.forEach(function (entry) {
      clearTimeout(entry.timer);
      entry.reject({ code: "DISCONNECTED", message: reasonVi || "Kết nối đã đóng." });
    });
    inFlight.clear();
  }

  function pumpSendQueue() {
    while (connState === "connected" && inFlight.size < MAX_IN_FLIGHT && sendQueue.length > 0) {
      const item = sendQueue.shift();
      const reqId = String(nextRequestId++);
      const envelope = {
        v: 1,
        kind: "request",
        type: item.type,
        request_id: reqId,
        data: item.data || {}
      };
      const rawJson = JSON.stringify(envelope);

      const timer = setTimeout(function () {
        if (inFlight.has(reqId)) {
          inFlight.delete(reqId);
          item.reject({
            code: "TIMEOUT",
            message: "Quá thời gian chờ phản hồi 5 giây (chưa xác định kết quả)."
          });
          pumpSendQueue();
        }
      }, REQUEST_TIMEOUT_MS);

      inFlight.set(reqId, {
        resolve: item.resolve,
        reject: item.reject,
        timer: timer,
        type: item.type
      });

      postNative({
        cmd: "send",
        json: rawJson,
        secret: Boolean(item.secret)
      });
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

  function queueDeliveryAck(scope, messageId) {
    if (!scope || !messageId) return;
    const key = scope + ":" + String(messageId);
    pendingAckMap.set(key, { scope: scope, message_id: String(messageId) });
    if (!ackFlushTimer) {
      ackFlushTimer = setTimeout(flushDeliveryAcks, 55);
    }
  }

  function flushDeliveryAcks() {
    ackFlushTimer = null;
    if (connState !== "connected" || pendingAckMap.size === 0) return;

    const all = Array.from(pendingAckMap.values());
    pendingAckMap.clear();

    for (let i = 0; i < all.length; i += 32) {
      const batch = all.slice(i, i + 32);
      request("delivery.ack", { messages: batch }).catch(function () {});
    }
  }

  function scheduleAutoReconnect(reasonText) {
    if (manualDisconnect || !autoReconnectEnabled) return;
    clearReconnectTimer();
    const delaySec = BACKOFF_STEPS_SEC[Math.min(reconnectAttempt, BACKOFF_STEPS_SEC.length - 1)];
    reconnectAttempt++;
    reconnectCountdownSec = delaySec;
    connState = "reconnecting";
    lastReason = reasonText || "Mất kết nối tới máy chủ.";

    emit("state", {
      state: connState,
      host: currentHost,
      port: currentPort,
      reason: lastReason,
      retryInSec: reconnectCountdownSec
    });

    reconnectTimer = setInterval(function () {
      reconnectCountdownSec--;
      if (reconnectCountdownSec <= 0) {
        clearReconnectTimer();
        connect(currentHost, currentPort, { isRetry: true });
      } else {
        emit("state", {
          state: "reconnecting",
          host: currentHost,
          port: currentPort,
          reason: lastReason,
          retryInSec: reconnectCountdownSec
        });
      }
    }, 1000);
  }

  function connect(host, port, opts) {
    const options = opts || {};
    const cleanHost = String(host || currentHost || "127.0.0.1").trim();
    const numPort = Number(port || currentPort || 5555);
    currentHost = cleanHost;
    currentPort = numPort;
    manualDisconnect = false;
    if (!options.isRetry) {
      reconnectAttempt = 0;
    }
    clearReconnectTimer();
    stopPingLoop();
    connState = "connecting";
    lastReason = "";
    emit("state", {
      state: "connecting",
      host: currentHost,
      port: currentPort,
      reason: "Đang thiết lập kết nối TCP..."
    });
    postNative({ cmd: "connect", host: currentHost, port: currentPort });
  }

  function disconnect() {
    manualDisconnect = true;
    clearReconnectTimer();
    stopPingLoop();
    failAllPendingRequests("Đã ngắt kết nối.");
    postNative({ cmd: "disconnect" });
  }

  /* Nhận toàn bộ sự kiện từ luồng C11 qua g_idle_add_full */
  window.__onNativeBridgeEvent = function (ev) {
    if (!ev || typeof ev !== "object") return;

    if (ev.bridge_event === "boot") {
      if (ev.default_host) currentHost = ev.default_host;
      if (ev.default_port) currentPort = Number(ev.default_port);
      emit("boot", ev);
      return;
    }

    if (ev.bridge_event === "store_loaded") {
      const waiters = storeWaiters.get(ev.key);
      if (waiters && waiters.length) {
        storeWaiters.delete(ev.key);
        waiters.forEach(function (fn) {
          fn(ev.data);
        });
      }
      return;
    }

    if (ev.bridge_event === "heartbeat") {
      /* Luồng C11 đã tự động phản hồi heartbeat.pong ngay lập tức */
      return;
    }

    if (ev.bridge_event === "state") {
      const st = ev.state;
      if (ev.host) currentHost = ev.host;
      if (ev.port) currentPort = Number(ev.port);

      if (st === "connecting") {
        connState = "connecting";
        emit("state", {
          state: "connecting",
          host: currentHost,
          port: currentPort,
          reason: "Đang kết nối tới " + currentHost + ":" + currentPort + "..."
        });
      } else if (st === "connected") {
        clearReconnectTimer();
        nextRequestId = 1;
        reconnectAttempt = 0;
        connState = "connected";
        lastReason = "";
        emit("state", {
          state: "connected",
          host: currentHost,
          port: currentPort,
          ready: ev.ready || null,
          reason: ""
        });
        startPingLoop();
        pumpSendQueue();
      } else if (st === "send_overflow") {
        emit("event", {
          type: "client.warning",
          data: { message: ev.reason || "Hàng đợi gửi đang đầy tạm thời." }
        });
      } else if (st === "disconnected" || st === "error") {
        stopPingLoop();
        rttMs = null;
        const reason = ev.reason || (st === "error" ? "Lỗi kết nối TCP." : "Máy chủ đã đóng kết nối.");
        failAllPendingRequests(reason);

        if (!manualDisconnect && autoReconnectEnabled) {
          scheduleAutoReconnect(reason);
        } else {
          connState = st;
          lastReason = reason;
          emit("state", {
            state: st,
            host: currentHost,
            port: currentPort,
            reason: reason
          });
        }
      }
      return;
    }

    if (ev.bridge_event === "frame" && ev.packet) {
      const pkt = ev.packet;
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
      } else if (pkt.kind === "event") {
        emit("event", pkt);
      }
    }
  };

  window.PulseBridge = {
    on: function (topic, fn) {
      if (listeners[topic]) listeners[topic].push(fn);
    },
    uiReady: function () {
      postNative({ cmd: "ui_ready" });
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
      postNative({ cmd: "set_title", title: String(title || "PulseChat") });
    },
    notifyDesktop: function (title, body, force) {
      postNative({
        cmd: "notify",
        title: String(title || "PulseChat"),
        body: String(body || ""),
        force: Boolean(force)
      });
    },
    saveStore: function (key, data) {
      postNative({ cmd: "save_store", key: String(key), data: data });
    },
    loadStore: function (key) {
      return new Promise(function (resolve) {
        const k = String(key);
        if (!storeWaiters.has(k)) storeWaiters.set(k, []);
        storeWaiters.get(k).push(resolve);
        if (!postNative({ cmd: "load_store", key: k })) {
          storeWaiters.delete(k);
          resolve(null);
        }
      });
    }
  };
})();
