/* ==========================================================================
   PulseChat — Main Desktop UI Controller, Virtualized Stream & UX Workflows
   ========================================================================== */
(function () {
  "use strict";

  const Icons = window.PulseIcons;
  const Fmt = window.PulseFmt;
  const Bridge = window.PulseBridge;
  const Sound = window.PulseSound;

  const EMOJI_LIST = [
    "😀", "😄", "😁", "😂", "🥹", "😊", "😍", "🤩",
    "😎", "🥳", "🤔", "🫡", "🙌", "👏", "👍", "👎",
    "❤️", "🔥", "✨", "🎉", "💯", "✅", "🚀", "💡",
    "📌", "📎", "💻", "🛠️", "⚡", "☕", "🍵", "🌟",
    "😅", "😢", "😮", "😴", "🤝", "🙏", "💪", "🎯"
  ];

  const VIRTUAL_THRESHOLD = 90;
  const VIRTUAL_WINDOW = 80;
  const VIRTUAL_EST_ROW_PX = 58;

  const state = {
    authMode: "login", /* login | register */
    authBusy: false,
    socketAuthed: false,
    me: null,          /* { user_id, username } */

    settings: {
      theme: "dark",   /* dark | light | system */
      accent: "indigo",
      fontScale: 1,
      soundEnabled: true,
      notifyEnabled: true,
      reducedMotion: false,
      lastHost: "127.0.0.1",
      lastPort: 5555,
      lastUsername: ""
    },

    sidebarFilter: "all", /* all | friends | groups | invites */
    activeRoomKey: null,  /* "dm:<uid>" | "group:<gid>" */
    inspectorOpen: true,
    roomSearchOpen: false,
    roomSearchQuery: "",

    friends: new Map(),          /* user_id -> { user_id, username, online } */
    incomingFriendReqs: [],      /* FriendRequest[] */
    outgoingFriendReqs: [],      /* FriendRequest[] */
    groups: new Map(),           /* group_id -> { group_id, name, visibility, owner_user_id, member_count, closed, closed_reason } */
    groupMembers: new Map(),     /* group_id -> Member[] */
    groupInvites: [],            /* GroupInvitation[] */

    rooms: new Map(),
    /* roomKey -> {
         key, scope: "direct"|"group", targetId,
         messages: Array<Msg>,
         unreadCount: 0,
         firstUnreadId: null,
         historyLoaded: false,
         historyLoading: false,
         nextAfterId: null,
         hasMoreHistory: false,
         draft: ""
       }
    */

    dedupSet: new Set(),
    dedupQueue: [],

    stagingReply: null,      /* { id, user, preview } */
    stagingAttachment: null, /* { name, mime, size, data } */
    peerActivityTimers: new Map(), /* roomKey -> { username, timer } */

    virtualStart: 0,
    stickToBottom: true,
    cmdkItems: [],
    cmdkIndex: 0
  };

  const dom = {};

  function $(id) {
    return document.getElementById(id);
  }

  function cacheDom() {
    const ids = [
      "appRoot", "authScreen", "workspaceScreen",
      "authBrandMark", "authConnPill", "authConnLabel", "authRttBadge",
      "hostInput", "portInput", "authConnReason", "btnReconnectAuth",
      "tabLogin", "tabRegister", "btnAuthSettings",
      "authFormTitle", "authFormSub", "authAlert", "authAlertIcon", "authAlertText",
      "authForm", "usernameInput", "usernameError", "passwordInput", "btnTogglePw", "passwordError",
      "confirmPwField", "confirmPwInput", "confirmPwError", "btnAuthSubmit", "authSubmitText",

      "drawerBackdrop", "leftSidebar", "sidebarBrandMark", "btnRefreshAll",
      "btnOpenCmdK", "cmdkSearchIcon", "inviteTabBadge",
      "btnOpenAddFriend", "btnOpenCreateGroup", "sidebarList",
      "dockConnPill", "dockConnLabel", "dockRttLabel",
      "dockAvatar", "dockUsername", "dockUserId",
      "btnToggleSound", "btnOpenSettings", "btnLogout",

      "chatHeader", "btnMobileSidebar", "roomHeaderAvatar", "roomHeaderName",
      "roomHeaderBadge", "roomHeaderSub", "btnRoomSearch", "btnRoomInvite", "btnToggleInspector",
      "workspaceNetBanner", "netBannerIcon", "netBannerText", "btnNetBannerReconnect",
      "roomSearchBar", "roomSearchIcon", "roomSearchInput", "roomSearchCount", "btnCloseRoomSearch",
      "messageViewport", "messageListInner",
      "btnScrollBottom", "scrollBottomIcon", "scrollBottomLabel", "scrollBottomBadge",
      "composerShell", "typingIndicator", "typingText", "byteCounterLabel",
      "composerBox", "composerReplyBar", "composerReplyIcon", "composerReplyText", "btnCancelReply",
      "composerAttachmentBar", "composerAttachIcon", "composerAttachText", "btnCancelAttach",
      "emojiPopover", "emojiGrid", "fileInput", "btnAttachFile", "composerTextarea",
      "btnEmojiPicker", "btnSendMsg",

      "inspectorPanel", "inspectorTitle", "btnCloseInspector", "inspectorBody",

      "cmdkModal", "cmdkModalIcon", "cmdkInput", "cmdkResults",
      "friendModal", "addFriendForm", "addFriendInput", "addFriendError", "outgoingRequestsList",
      "createGroupModal", "createGroupForm", "groupNameInput", "groupNameError", "groupVisSelect",
      "groupInviteModal", "groupInviteForm", "inviteGroupIdInput", "inviteUsernameInput", "groupInviteError", "quickInviteFriends",
      "settingsModal", "themeSelector", "accentSelector", "fontScaleSelector",
      "toggleSoundSetting", "toggleNotifySetting", "toggleMotionSetting",

      "contextMenu", "floatingTooltip", "toastStack"
    ];
    ids.forEach(function (id) {
      dom[id] = $(id);
    });
  }

  function injectStaticIcons() {
    dom.authBrandMark.innerHTML = Icons.svg("bolt");
    dom.btnReconnectAuth.innerHTML = Icons.svg("refresh", "icon-sm") + "<span>Kết nối lại</span>";
    dom.btnAuthSettings.innerHTML = Icons.svg("settings");
    dom.btnTogglePw.innerHTML = Icons.svg("eye", "icon-sm");

    dom.sidebarBrandMark.innerHTML = Icons.svg("bolt", "icon-sm");
    dom.btnRefreshAll.innerHTML = Icons.svg("refresh", "icon-sm");
    dom.cmdkSearchIcon.innerHTML = Icons.svg("search", "icon-sm");
    dom.btnOpenAddFriend.innerHTML = Icons.svg("userPlus", "icon-sm") + "<span>Kết bạn</span>";
    dom.btnOpenCreateGroup.innerHTML = Icons.svg("plus", "icon-sm") + "<span>Tạo nhóm</span>";
    dom.btnOpenSettings.innerHTML = Icons.svg("settings", "icon-sm");
    dom.btnLogout.innerHTML = Icons.svg("logOut", "icon-sm");

    dom.btnMobileSidebar.innerHTML = Icons.svg("menu");
    dom.btnRoomSearch.innerHTML = Icons.svg("search", "icon-sm");
    dom.btnRoomInvite.innerHTML = Icons.svg("userPlus", "icon-sm");
    dom.btnToggleInspector.innerHTML = Icons.svg("panelRight", "icon-sm");
    dom.netBannerIcon.innerHTML = Icons.svg("wifiOff", "icon-sm");
    dom.roomSearchIcon.innerHTML = Icons.svg("search", "icon-sm");
    dom.btnCloseRoomSearch.innerHTML = Icons.svg("x", "icon-sm");
    dom.scrollBottomIcon.innerHTML = Icons.svg("chevronDown", "icon-sm");
    dom.composerReplyIcon.innerHTML = Icons.svg("reply", "icon-sm");
    dom.btnCancelReply.innerHTML = Icons.svg("x", "icon-sm");
    dom.composerAttachIcon.innerHTML = Icons.svg("paperclip", "icon-sm");
    dom.btnCancelAttach.innerHTML = Icons.svg("x", "icon-sm");
    dom.btnAttachFile.innerHTML = Icons.svg("paperclip");
    dom.btnEmojiPicker.innerHTML = Icons.svg("smile");
    dom.btnSendMsg.innerHTML = Icons.svg("send", "icon-sm");
    dom.btnCloseInspector.innerHTML = Icons.svg("x", "icon-sm");
    dom.cmdkModalIcon.innerHTML = Icons.svg("search");

    document.querySelectorAll("[data-close-modal]").forEach(function (btn) {
      if (!btn.textContent.trim()) {
        btn.innerHTML = Icons.svg("x", "icon-sm");
      }
    });

    dom.emojiGrid.innerHTML = EMOJI_LIST.map(function (em) {
      return '<button type="button" class="emoji-cell" data-emoji="' + em + '">' + em + "</button>";
    }).join("");

    updateSoundButtonIcon();
  }

  /* ========================================================================
     Theme, Settings & Persistence
     ======================================================================== */
  const mediaLight = window.matchMedia ? window.matchMedia("(prefers-color-scheme: light)") : null;

  function effectiveTheme() {
    if (state.settings.theme === "system") {
      return mediaLight && mediaLight.matches ? "light" : "dark";
    }
    return state.settings.theme === "light" ? "light" : "dark";
  }

  function applySettingsToDom() {
    const html = document.documentElement;
    html.setAttribute("data-theme", effectiveTheme());
    html.setAttribute("data-accent", state.settings.accent || "indigo");
    html.setAttribute("data-reduced-motion", state.settings.reducedMotion ? "true" : "false");
    html.style.setProperty("--font-scale", String(state.settings.fontScale || 1));

    dom.themeSelector.querySelectorAll("[data-theme-choice]").forEach(function (b) {
      b.classList.toggle("active", b.getAttribute("data-theme-choice") === state.settings.theme);
    });
    dom.accentSelector.querySelectorAll("[data-accent-choice]").forEach(function (b) {
      b.classList.toggle("active", b.getAttribute("data-accent-choice") === state.settings.accent);
    });
    dom.fontScaleSelector.querySelectorAll("[data-scale-choice]").forEach(function (b) {
      b.classList.toggle("active", Number(b.getAttribute("data-scale-choice")) === Number(state.settings.fontScale));
    });

    dom.toggleSoundSetting.setAttribute("aria-checked", state.settings.soundEnabled ? "true" : "false");
    dom.toggleNotifySetting.setAttribute("aria-checked", state.settings.notifyEnabled ? "true" : "false");
    dom.toggleMotionSetting.setAttribute("aria-checked", state.settings.reducedMotion ? "true" : "false");

    updateSoundButtonIcon();
    if (state.activeRoomKey) {
      renderMessages({ preserveScroll: true });
    }
  }

  function persistSettings() {
    Bridge.saveStore("settings", state.settings);
  }

  function updateSoundButtonIcon() {
    if (!dom.btnToggleSound) return;
    dom.btnToggleSound.innerHTML = Icons.svg(
      state.settings.soundEnabled ? "volume" : "volumeOff",
      "icon-sm"
    );
  }

  /* Lưu lịch sử nhóm & tin chưa gửi phía client theo từng user_id */
  let saveHistoryTimer = null;
  function scheduleSaveLocalHistory() {
    if (!state.me) return;
    if (saveHistoryTimer) clearTimeout(saveHistoryTimer);
    saveHistoryTimer = setTimeout(function () {
      saveHistoryTimer = null;
      if (!state.me) return;
      const serialized = {};
      state.rooms.forEach(function (room, key) {
        if (room.scope === "group" || room.messages.some(function (m) { return m.status === "failed" || m.status === "queued"; })) {
          serialized[key] = room.messages.slice(-160);
        }
      });
      const safeKey = "hist_u" + String(state.me.user_id).replace(/[^0-9]/g, "");
      Bridge.saveStore(safeKey, { rooms: serialized });
    }, 350);
  }

  /* ========================================================================
     Toasts, Tooltips & Context Menu
     ======================================================================== */
  function showToast(type, title, desc) {
    const el = document.createElement("div");
    el.className = "toast " + (type || "info");
    const iconName =
      type === "success" ? "check" :
      type === "error" ? "alert" :
      type === "warning" ? "clock" : "bell";

    el.innerHTML =
      '<span class="toast-icon">' + Icons.svg(iconName) + "</span>" +
      '<div class="toast-body">' +
      '<div class="toast-title">' + Fmt.escapeHtml(title) + "</div>" +
      (desc ? '<div class="toast-desc">' + Fmt.escapeHtml(desc) + "</div>" : "") +
      "</div>";

    dom.toastStack.appendChild(el);
    setTimeout(function () {
      el.classList.add("leaving");
      setTimeout(function () {
        if (el.parentNode) el.parentNode.removeChild(el);
      }, 180);
    }, 3800);
  }

  function closeContextMenu() {
    dom.contextMenu.hidden = true;
    dom.contextMenu.innerHTML = "";
  }

  function openContextMenu(x, y, items) {
    dom.contextMenu.innerHTML = items.map(function (it, idx) {
      if (it.sep) return '<div class="context-sep"></div>';
      return (
        '<button type="button" class="context-item' + (it.danger ? " danger" : "") + '" data-ctx-idx="' + idx + '">' +
        (it.icon ? Icons.svg(it.icon, "icon-sm") : "") +
        "<span>" + Fmt.escapeHtml(it.label) + "</span></button>"
      );
    }).join("");
    dom.contextMenu.hidden = false;

    const rect = dom.contextMenu.getBoundingClientRect();
    const left = Math.min(x, window.innerWidth - rect.width - 10);
    const top = Math.min(y, window.innerHeight - rect.height - 10);
    dom.contextMenu.style.left = Math.max(8, left) + "px";
    dom.contextMenu.style.top = Math.max(8, top) + "px";

    dom.contextMenu.querySelectorAll("[data-ctx-idx]").forEach(function (btn) {
      btn.addEventListener("click", function () {
        const item = items[Number(btn.getAttribute("data-ctx-idx"))];
        closeContextMenu();
        if (item && item.action) item.action();
      });
    });
  }

  /* ========================================================================
     Room & Message Data Model
     ======================================================================== */
  function ensureRoom(scope, targetId) {
    const key = (scope === "direct" ? "dm:" : "group:") + String(targetId);
    if (!state.rooms.has(key)) {
      state.rooms.set(key, {
        key: key,
        scope: scope,
        targetId: String(targetId),
        messages: [],
        unreadCount: 0,
        firstUnreadId: null,
        historyLoaded: scope === "group",
        historyLoading: false,
        nextAfterId: null,
        hasMoreHistory: false,
        draft: ""
      });
    }
    return state.rooms.get(key);
  }

  function rememberDedup(scope, messageId) {
    if (!messageId) return false;
    const k = scope + ":" + String(messageId);
    if (state.dedupSet.has(k)) return true;
    state.dedupSet.add(k);
    state.dedupQueue.push(k);
    if (state.dedupQueue.length > 10000) {
      const oldest = state.dedupQueue.shift();
      state.dedupSet.delete(oldest);
    }
    return false;
  }

  function sortRoomMessages(room) {
    room.messages.sort(function (a, b) {
      const ta = Number(a.created_at || 0);
      const tb = Number(b.created_at || 0);
      if (ta !== tb) return ta - tb;
      const ida = Number(a.message_id || 0);
      const idb = Number(b.message_id || 0);
      if (ida && idb && ida !== idb) return ida - idb;
      return 0;
    });
  }

  function upsertMessage(room, msg, opts) {
    const options = opts || {};
    const existingIdx = room.messages.findIndex(function (m) {
      if (msg.message_id && m.message_id && String(m.message_id) === String(msg.message_id)) return true;
      if (msg.client_msg_id && m.client_msg_id && m.client_msg_id === msg.client_msg_id) return true;
      return false;
    });

    if (existingIdx !== -1) {
      const prev = room.messages[existingIdx];
      const merged = Object.assign({}, prev, msg, { animate: false });
      room.messages[existingIdx] = merged;
      return merged;
    } else {
      const inserted = Object.assign({ animate: Boolean(options.animate) }, msg);
      room.messages.push(inserted);
      sortRoomMessages(room);
      return inserted;
    }
  }

  function addSystemMessage(roomKey, text, createdAt) {
    const parts = roomKey.split(":");
    const room = ensureRoom(parts[0] === "dm" ? "direct" : "group", parts[1]);
    room.messages.push({
      local_id: "sys_" + Date.now() + "_" + Math.random().toString(36).slice(2, 7),
      kind: "system",
      text: text,
      created_at: createdAt || Date.now()
    });
    sortRoomMessages(room);
    if (state.activeRoomKey === roomKey) {
      renderMessages({ scrollToBottomIfStuck: true });
    }
    renderSidebar();
  }

  function updateWindowBadgeTitle() {
    let totalUnread = 0;
    state.rooms.forEach(function (r) {
      totalUnread += r.unreadCount;
    });
    const invCount = state.incomingFriendReqs.length + state.groupInvites.length;
    const sum = totalUnread + invCount;
    if (state.me) {
      Bridge.setTitle(
        (sum > 0 ? "(" + sum + ") " : "") + "@" + state.me.username + " — PulseChat TCP"
      );
    } else {
      Bridge.setTitle("PulseChat — TCP Realtime Workspace");
    }
  }

  /* ========================================================================
     Connection State & Auth Workflows
     ======================================================================== */
  function renderConnectionIndicators() {
    const st = Bridge.getState();
    const pillClasses = ["connected", "connecting", "reconnecting", "disconnected", "error"];

    [dom.authConnPill, dom.dockConnPill].forEach(function (el) {
      pillClasses.forEach(function (c) { el.classList.remove(c); });
      el.classList.add(st.state);
    });

    let labelVi = "Chưa kết nối";
    if (st.state === "connected") labelVi = "Đã kết nối · " + st.host + ":" + st.port;
    else if (st.state === "connecting") labelVi = "Đang kết nối...";
    else if (st.state === "reconnecting") labelVi = "Thử lại sau " + st.retryInSec + "s";
    else if (st.state === "error") labelVi = "Lỗi kết nối";
    else labelVi = "Mất kết nối";

    dom.authConnLabel.textContent = labelVi;
    dom.dockConnLabel.textContent = st.state === "connected" ? "Đã kết nối" : labelVi;

    const rttText = st.rttMs != null ? "RTT " + st.rttMs + " ms" : "RTT -- ms";
    dom.authRttBadge.textContent = rttText;
    dom.dockRttLabel.textContent = st.rttMs != null ? st.rttMs + " ms" : "-- ms";

    if (st.state === "connected") {
      dom.authConnReason.textContent = "Đường truyền TCP sẵn sàng xác thực giao thức v1.";
      dom.authConnReason.classList.remove("is-error");
    } else {
      dom.authConnReason.textContent = st.reason || "Đang chờ kết nối tới máy chủ.";
      dom.authConnReason.classList.toggle("is-error", st.state === "error" || st.state === "disconnected");
    }

    if (state.me) {
      if (st.state === "connected" && state.socketAuthed) {
        dom.workspaceNetBanner.hidden = true;
      } else if (st.state === "connected" && !state.socketAuthed) {
        dom.workspaceNetBanner.hidden = false;
        dom.workspaceNetBanner.classList.remove("error");
        dom.netBannerText.textContent = "Đường truyền TCP đã khôi phục! Nhấn Xác thực lại để tiếp tục phiên và tự động gửi các tin đang chờ.";
        dom.btnNetBannerReconnect.textContent = "Xác thực lại";
      } else {
        dom.workspaceNetBanner.hidden = false;
        dom.workspaceNetBanner.classList.toggle("error", st.state === "error");
        dom.btnNetBannerReconnect.textContent = "Kết nối ngay";
        dom.netBannerText.textContent =
          st.state === "reconnecting"
            ? (st.reason || "Mất kết nối.") + " Tự động kết nối lại sau " + st.retryInSec + " giây — tin nháp & tin chờ gửi vẫn được giữ nguyên."
            : (st.reason || "Kết nối TCP tạm gián đoạn. Nhấn Kết nối ngay để khôi phục.");
      }
    }
  }

  function setAuthMode(mode) {
    state.authMode = mode === "register" ? "register" : "login";
    const isReg = state.authMode === "register";
    dom.tabLogin.classList.toggle("active", !isReg);
    dom.tabLogin.setAttribute("aria-selected", !isReg ? "true" : "false");
    dom.tabRegister.classList.toggle("active", isReg);
    dom.tabRegister.setAttribute("aria-selected", isReg ? "true" : "false");

    dom.authFormTitle.textContent = isReg ? "Tạo tài khoản mới" : "Chào mừng trở lại";
    dom.authFormSub.textContent = isReg
      ? "Đăng ký nhanh tài khoản trên máy chủ TCP và tự động đăng nhập ngay."
      : "Nhập thông tin tài khoản để đồng bộ tin nhắn chờ và danh sách phòng.";
    dom.confirmPwField.hidden = !isReg;
    dom.authSubmitText.textContent = isReg ? "Đăng ký & Đăng nhập" : "Đăng nhập ngay";
    hideAuthAlert();
    clearAuthFieldErrors();
  }

  function showAuthAlert(kind, message) {
    dom.authAlert.hidden = false;
    dom.authAlert.classList.toggle("success", kind === "success");
    dom.authAlertIcon.innerHTML = Icons.svg(kind === "success" ? "check" : "alert", "icon-sm");
    dom.authAlertText.textContent = message;
  }

  function hideAuthAlert() {
    dom.authAlert.hidden = true;
  }

  function clearAuthFieldErrors() {
    dom.usernameError.textContent = "";
    dom.passwordError.textContent = "";
    dom.confirmPwError.textContent = "";
    dom.usernameInput.classList.remove("has-error");
    dom.passwordInput.classList.remove("has-error");
    dom.confirmPwInput.classList.remove("has-error");
  }

  function validateEndpointInputs() {
    const host = dom.hostInput.value.trim();
    const port = Number(dom.portInput.value);
    if (!host) {
      showAuthAlert("error", "Vui lòng nhập địa chỉ Host máy chủ (ví dụ 127.0.0.1).");
      return null;
    }
    if (!Number.isInteger(port) || port < 1 || port > 65535) {
      showAuthAlert("error", "Cổng TCP phải nằm trong khoảng từ 1 đến 65535.");
      return null;
    }
    return { host: host, port: port };
  }

  async function handleAuthSubmit(ev) {
    ev.preventDefault();
    if (state.authBusy) return;
    clearAuthFieldErrors();
    hideAuthAlert();

    const uCheck = Fmt.validateUsername(dom.usernameInput.value);
    if (!uCheck.ok) {
      dom.usernameError.textContent = uCheck.error;
      dom.usernameInput.classList.add("has-error");
      dom.usernameInput.focus();
      return;
    }

    const pw = dom.passwordInput.value;
    const pCheck = Fmt.validatePassword(pw);
    if (!pCheck.ok) {
      dom.passwordError.textContent = pCheck.error;
      dom.passwordInput.classList.add("has-error");
      dom.passwordInput.focus();
      return;
    }

    if (state.authMode === "register" && dom.confirmPwInput.value !== pw) {
      dom.confirmPwError.textContent = "Mật khẩu xác nhận không khớp.";
      dom.confirmPwInput.classList.add("has-error");
      dom.confirmPwInput.focus();
      return;
    }

    const ep = validateEndpointInputs();
    if (!ep) return;

    if (Bridge.getState().state !== "connected") {
      showAuthAlert("error", "Chưa kết nối tới máy chủ TCP. Đang thử kết nối tới " + ep.host + ":" + ep.port + "...");
      Bridge.connect(ep.host, ep.port);
      return;
    }

    state.authBusy = true;
    dom.btnAuthSubmit.disabled = true;
    dom.authSubmitText.textContent = state.authMode === "register" ? "Đang tạo tài khoản..." : "Đang xác thực...";

    try {
      if (state.authMode === "register") {
        await Bridge.request("auth.register", { username: uCheck.value, password: pw }, { secret: true });
        showAuthAlert("success", "Đăng ký thành công! Đang đăng nhập vào không gian trò chuyện...");
      }

      const loginData = await Bridge.request("auth.login", { username: uCheck.value, password: pw }, { secret: true });
      dom.passwordInput.value = "";
      dom.confirmPwInput.value = "";

      state.settings.lastHost = ep.host;
      state.settings.lastPort = ep.port;
      state.settings.lastUsername = uCheck.value;
      persistSettings();

      await enterWorkspace(loginData.user);
    } catch (err) {
      showAuthAlert("error", Fmt.friendlyError(err));
    } finally {
      state.authBusy = false;
      dom.btnAuthSubmit.disabled = false;
      dom.authSubmitText.textContent = state.authMode === "register" ? "Đăng ký & Đăng nhập" : "Đăng nhập ngay";
    }
  }

  async function enterWorkspace(userObj) {
    state.socketAuthed = true;
    state.me = {
      user_id: String(userObj.user_id),
      username: String(userObj.username)
    };

    const pal = Fmt.paletteFor(state.me.username);
    dom.dockAvatar.style.background = pal.bg;
    dom.dockAvatar.innerHTML = Fmt.escapeHtml(Fmt.initialsFor(state.me.username)) + '<span class="presence-dot online"></span>';
    dom.dockUsername.textContent = state.me.username;
    dom.dockUserId.textContent = "#" + state.me.user_id;

    dom.authScreen.hidden = true;
    dom.workspaceScreen.hidden = false;
    renderConnectionIndicators();
    updateWindowBadgeTitle();

    /* Khôi phục cache cục bộ của nhóm & tin chờ gửi */
    const safeKey = "hist_u" + String(state.me.user_id).replace(/[^0-9]/g, "");
    const cached = await Bridge.loadStore(safeKey);
    if (cached && cached.rooms && typeof cached.rooms === "object") {
      Object.keys(cached.rooms).forEach(function (rKey) {
        const parts = rKey.split(":");
        if (parts.length === 2) {
          const room = ensureRoom(parts[0] === "dm" ? "direct" : "group", parts[1]);
          const arr = Array.isArray(cached.rooms[rKey]) ? cached.rooms[rKey] : [];
          arr.forEach(function (m) {
            if (m.status === "sending") m.status = "failed";
            upsertMessage(room, m, { animate: false });
          });
        }
      });
    }

    await syncAllServerLists();
    flushQueuedMessagesOnReconnect();
  }

  async function fetchAllPages(type, baseData, mapItemFn) {
    let afterId = null;
    const collected = [];
    for (let page = 0; page < 16; page++) {
      const payload = Object.assign({}, baseData);
      if (afterId) payload.after_id = String(afterId);
      const res = await Bridge.request(type, payload);
      const items = Array.isArray(res.items) ? res.items : [];
      items.forEach(function (it) {
        collected.push(mapItemFn ? mapItemFn(it) : it);
      });
      if (!res.has_more || !res.next_after_id) break;
      afterId = res.next_after_id;
    }
    return collected;
  }

  async function syncAllServerLists() {
    if (!state.me || Bridge.getState().state !== "connected") return;
    try {
      const results = await Promise.all([
        fetchAllPages("friend.list", {}),
        fetchAllPages("friend.request.list", { direction: "incoming" }),
        fetchAllPages("friend.request.list", { direction: "outgoing" }),
        fetchAllPages("group.list", {}),
        fetchAllPages("group.closed.list", {}),
        fetchAllPages("group.invite.list", {})
      ]);

      state.friends.clear();
      results[0].forEach(function (fr) {
        state.friends.set(String(fr.user_id), {
          user_id: String(fr.user_id),
          username: fr.username,
          online: Boolean(fr.online)
        });
        ensureRoom("direct", fr.user_id);
      });

      state.incomingFriendReqs = results[1];
      state.outgoingFriendReqs = results[2];

      state.groups.clear();
      results[3].forEach(function (g) {
        state.groups.set(String(g.group_id), {
          group_id: String(g.group_id),
          name: g.name,
          visibility: g.visibility,
          owner_user_id: String(g.owner_user_id),
          member_count: Number(g.member_count || 1),
          closed: false
        });
        ensureRoom("group", g.group_id);
      });

      results[4].forEach(function (cg) {
        const gid = String(cg.group_id);
        state.groups.set(gid, {
          group_id: gid,
          name: cg.group_name || ("Nhóm #" + gid),
          visibility: "private",
          owner_user_id: String(cg.by_user_id || "0"),
          member_count: 0,
          closed: true,
          closed_at: cg.closed_at
        });
        ensureRoom("group", gid);
      });

      state.groupInvites = results[5];

      renderSidebar();
      renderOutgoingFriendRequests();
      updateWindowBadgeTitle();

      /* Tự động mở hội thoại đầu tiên nếu chưa chọn phòng nào */
      if (!state.activeRoomKey) {
        const firstFriend = Array.from(state.friends.values())[0];
        const firstGroup = Array.from(state.groups.values()).find(function (g) { return !g.closed; });
        if (firstGroup) {
          selectRoom("group:" + firstGroup.group_id);
        } else if (firstFriend) {
          selectRoom("dm:" + firstFriend.user_id);
        } else {
          renderRoomHeaderAndStage();
        }
      } else {
        renderRoomHeaderAndStage();
      }
    } catch (err) {
      if (err && err.code === "AUTH_REQUIRED") {
        resetToAuthScreen("Phiên đăng nhập đã hết hạn, vui lòng đăng nhập lại.");
      }
    }
  }

  function resetToAuthScreen(alertMsg) {
    state.socketAuthed = false;
    state.me = null;
    state.activeRoomKey = null;
    state.friends.clear();
    state.groups.clear();
    state.groupMembers.clear();
    state.incomingFriendReqs = [];
    state.outgoingFriendReqs = [];
    state.groupInvites = [];
    state.rooms.clear();

    dom.workspaceScreen.hidden = true;
    dom.authScreen.hidden = false;
    if (alertMsg) {
      showAuthAlert("error", alertMsg);
    } else {
      hideAuthAlert();
    }
    updateWindowBadgeTitle();
  }

  async function handleLogout() {
    Bridge.setAutoReconnect(false);
    try {
      if (Bridge.getState().state === "connected") {
        await Bridge.request("auth.logout", {});
      }
    } catch (_) {}
    resetToAuthScreen("");
    const ep = {
      host: dom.hostInput.value.trim() || state.settings.lastHost || "127.0.0.1",
      port: Number(dom.portInput.value) || state.settings.lastPort || 5555
    };
    setTimeout(function () {
      Bridge.setAutoReconnect(true);
      Bridge.connect(ep.host, ep.port);
    }, 180);
  }

  /* ========================================================================
     Sidebar Rendering
     ======================================================================== */
  function getRoomDisplayMeta(room) {
    if (room.scope === "direct") {
      const fr = state.friends.get(room.targetId);
      const name = fr ? fr.username : ("Người dùng #" + room.targetId);
      return {
        name: name,
        online: fr ? fr.online : false,
        isGroup: false,
        closed: false,
        sub: fr ? (fr.online ? "Đang trực tuyến" : "Ngoại tuyến") : "Cuộc trò chuyện cá nhân"
      };
    }
    const grp = state.groups.get(room.targetId);
    const name = grp ? grp.name : ("Nhóm #" + room.targetId);
    const closed = grp ? Boolean(grp.closed) : false;
    return {
      name: name,
      online: false,
      isGroup: true,
      visibility: grp ? grp.visibility : "private",
      closed: closed,
      memberCount: grp ? grp.member_count : 0,
      ownerId: grp ? grp.owner_user_id : "0",
      sub: closed
        ? "Nhóm đã đóng · Chỉ đọc"
        : ((grp && grp.visibility === "public" ? "Công khai" : "Riêng tư") + " · " + (grp ? grp.member_count : 1) + " thành viên")
    };
  }

  function renderSidebar() {
    const invTotal = state.incomingFriendReqs.length + state.groupInvites.length;
    dom.inviteTabBadge.hidden = invTotal === 0;
    dom.inviteTabBadge.textContent = String(invTotal);

    document.querySelectorAll(".sidebar-tab").forEach(function (btn) {
      btn.classList.toggle("active", btn.getAttribute("data-filter") === state.sidebarFilter);
    });

    if (state.sidebarFilter === "invites") {
      renderSidebarInvites();
      return;
    }

    const items = [];
    state.rooms.forEach(function (room) {
      if (state.sidebarFilter === "friends" && room.scope !== "direct") return;
      if (state.sidebarFilter === "groups" && room.scope !== "group") return;
      if (room.scope === "direct" && !state.friends.has(room.targetId) && room.messages.length === 0) return;
      if (room.scope === "group" && !state.groups.has(room.targetId) && room.messages.length === 0) return;
      const lastMsg = room.messages.length ? room.messages[room.messages.length - 1] : null;
      items.push({
        room: room,
        meta: getRoomDisplayMeta(room),
        lastTs: lastMsg ? Number(lastMsg.created_at || 0) : 0,
        lastMsg: lastMsg
      });
    });

    items.sort(function (a, b) {
      if (a.meta.closed !== b.meta.closed) return a.meta.closed ? 1 : -1;
      if (b.lastTs !== a.lastTs) return b.lastTs - a.lastTs;
      return a.meta.name.localeCompare(b.meta.name, "vi");
    });

    if (items.length === 0) {
      dom.sidebarList.innerHTML =
        '<div class="empty-state" style="padding: 36px 16px;">' +
        '<div class="empty-state-glyph">' + Icons.svg("messageSquare") + "</div>" +
        "<h3>Chưa có cuộc trò chuyện</h3>" +
        "<p>Hãy kết bạn mới hoặc tạo một nhóm chat để bắt đầu trao đổi thời gian thực.</p>" +
        "</div>";
      return;
    }

    dom.sidebarList.innerHTML = items.map(function (entry) {
      const r = entry.room;
      const m = entry.meta;
      const pal = Fmt.paletteFor(m.name);
      const isActive = state.activeRoomKey === r.key;
      const hasUnread = r.unreadCount > 0;
      let preview = m.sub;
      if (entry.lastMsg) {
        if (entry.lastMsg.kind === "system") {
          preview = entry.lastMsg.text;
        } else {
          const prefix =
            state.me && String(entry.lastMsg.sender_id) === String(state.me.user_id)
              ? "Bạn: "
              : (m.isGroup ? (entry.lastMsg.sender_username || "") + ": " : "");
          preview = prefix + Fmt.previewPlainText(entry.lastMsg.text);
        }
      }

      const timeStr = entry.lastTs ? Fmt.formatTimeHHMM(entry.lastTs) : "";
      const visIcon = m.isGroup
        ? (m.closed ? Icons.svg("lock", "icon-sm") : Icons.svg(m.visibility === "public" ? "globe" : "hash", "icon-sm"))
        : "";

      return (
        '<button type="button" class="room-item' +
        (isActive ? " active" : "") +
        (hasUnread ? " unread" : "") +
        '" data-room-key="' + Fmt.escapeHtml(r.key) + '">' +
        '<div class="avatar' + (m.isGroup ? " avatar-group" : "") + '" style="background:' + pal.bg + '">' +
        Fmt.escapeHtml(Fmt.initialsFor(m.name)) +
        (!m.isGroup ? '<span class="presence-dot ' + (m.online ? "online" : "") + '"></span>' : "") +
        "</div>" +
        '<div class="room-info">' +
        '<div class="room-top-line">' +
        '<span class="room-name">' + visIcon + "<span>" + Fmt.escapeHtml(m.name) + "</span></span>" +
        '<span class="room-time">' + Fmt.escapeHtml(timeStr) + "</span>" +
        "</div>" +
        '<div class="room-bottom-line">' +
        '<span class="room-preview">' + Fmt.escapeHtml(preview) + "</span>" +
        (hasUnread ? '<span class="badge">' + r.unreadCount + "</span>" : "") +
        "</div>" +
        "</div>" +
        "</button>"
      );
    }).join("");
  }

  function renderSidebarInvites() {
    let html = "";

    if (state.incomingFriendReqs.length > 0) {
      html += '<div class="sidebar-section-header"><span>LỜI MỜI KẾT BẠN (' + state.incomingFriendReqs.length + ")</span></div>";
      state.incomingFriendReqs.forEach(function (req) {
        const sender = req.sender || req.from || {};
        const uname = sender.username || "user";
        const pal = Fmt.paletteFor(uname);
        html +=
          '<div class="invite-card">' +
          '<div class="invite-card-head">' +
          '<div class="avatar avatar-sm" style="background:' + pal.bg + '">' + Fmt.escapeHtml(Fmt.initialsFor(uname)) + "</div>" +
          "<div><div class=\"invite-card-title\">@" + Fmt.escapeHtml(uname) + "</div>" +
          '<div class="invite-card-sub">Muốn kết bạn với bạn</div></div></div>' +
          '<div class="invite-card-actions">' +
          '<button type="button" class="btn btn-primary btn-sm" data-accept-freq="' + Fmt.escapeHtml(req.friend_request_id) + '">Chấp nhận</button>' +
          '<button type="button" class="btn btn-secondary btn-sm" data-reject-freq="' + Fmt.escapeHtml(req.friend_request_id) + '">Từ chối</button>' +
          "</div></div>";
      });
    }

    if (state.groupInvites.length > 0) {
      html += '<div class="sidebar-section-header"><span>LỜI MỜI VÀO NHÓM (' + state.groupInvites.length + ")</span></div>";
      state.groupInvites.forEach(function (inv) {
        const inviter = inv.inviter ? inv.inviter.username : "user";
        const gname = inv.group_name || ("Nhóm #" + inv.group_id);
        const pal = Fmt.paletteFor(gname);
        html +=
          '<div class="invite-card">' +
          '<div class="invite-card-head">' +
          '<div class="avatar avatar-sm avatar-group" style="background:' + pal.bg + '">' + Fmt.escapeHtml(Fmt.initialsFor(gname)) + "</div>" +
          "<div><div class=\"invite-card-title\">" + Fmt.escapeHtml(gname) + "</div>" +
          '<div class="invite-card-sub">Mời bởi @' + Fmt.escapeHtml(inviter) + "</div></div></div>" +
          '<div class="invite-card-actions">' +
          '<button type="button" class="btn btn-primary btn-sm" data-accept-ginv="' + Fmt.escapeHtml(inv.invitation_id) + '">Tham gia</button>' +
          '<button type="button" class="btn btn-secondary btn-sm" data-reject-ginv="' + Fmt.escapeHtml(inv.invitation_id) + '">Từ chối</button>' +
          "</div></div>";
      });
    }

    if (!html) {
      html =
        '<div class="empty-state" style="padding: 36px 16px;">' +
        '<div class="empty-state-glyph">' + Icons.svg("inbox") + "</div>" +
        "<h3>Không có lời mời chờ xử lý</h3>" +
        "<p>Khi có lời mời kết bạn hoặc lời mời tham gia nhóm mới, chúng sẽ xuất hiện ngay tại đây.</p>" +
        "</div>";
    }
    dom.sidebarList.innerHTML = html;
  }

  /* ========================================================================
     Selecting Room, Loading History & Rendering Virtualized Messages
     ======================================================================== */
  async function selectRoom(roomKey) {
    if (!roomKey) return;
    if (state.activeRoomKey && state.rooms.has(state.activeRoomKey)) {
      state.rooms.get(state.activeRoomKey).draft = dom.composerTextarea.value;
    }

    state.activeRoomKey = roomKey;
    state.virtualStart = 0;
    state.stickToBottom = true;
    dom.leftSidebar.classList.remove("mobile-open");
    dom.drawerBackdrop.classList.remove("visible");

    const parts = roomKey.split(":");
    const room = ensureRoom(parts[0] === "dm" ? "direct" : "group", parts[1]);
    room.unreadCount = 0;
    updateWindowBadgeTitle();

    dom.composerTextarea.value = room.draft || "";
    autoResizeTextarea();
    updateComposerByteCounter();

    renderSidebar();
    renderRoomHeaderAndStage();

    if (room.scope === "direct" && !room.historyLoaded && !room.historyLoading) {
      await loadDirectHistory(room, false);
    } else if (room.scope === "group") {
      const grp = state.groups.get(room.targetId);
      if (grp && !grp.closed) {
        loadGroupMembers(room.targetId);
      }
    }
  }

  async function loadDirectHistory(room, onlyOneMorePage) {
    if (Bridge.getState().state !== "connected") return;
    room.historyLoading = true;
    if (state.activeRoomKey === room.key && room.messages.length === 0) {
      renderMessages({ scrollToBottomIfStuck: true });
    }

    try {
      const pagesToFetch = onlyOneMorePage ? 1 : 3;
      for (let p = 0; p < pagesToFetch; p++) {
        const reqData = { peer_user_id: room.targetId, limit: 32 };
        if (room.nextAfterId) reqData.after_id = String(room.nextAfterId);
        const res = await Bridge.request("direct.history", reqData);
        const items = Array.isArray(res.items) ? res.items : [];
        items.forEach(function (it) {
          rememberDedup("direct", it.message_id);
          upsertMessage(room, {
            message_id: String(it.message_id),
            client_msg_id: it.client_msg_id,
            sender_id: String(it.sender_id),
            sender_username: it.sender_username,
            recipient_id: String(it.recipient_id),
            text: it.text,
            created_at: Number(it.created_at),
            delivered_at: Number(it.delivered_at || 0),
            status: Number(it.delivered_at || 0) > 0 ? "delivered" : "sent"
          });
        });
        room.hasMoreHistory = Boolean(res.has_more);
        room.nextAfterId = res.next_after_id ? String(res.next_after_id) : null;
        if (!room.hasMoreHistory || !room.nextAfterId) break;
      }
      room.historyLoaded = true;
    } catch (_) {
    } finally {
      room.historyLoading = false;
      if (state.activeRoomKey === room.key) {
        renderMessages({ scrollToBottomIfStuck: !onlyOneMorePage, preserveScroll: onlyOneMorePage });
        renderSidebar();
      }
    }
  }

  async function loadGroupMembers(groupId) {
    if (Bridge.getState().state !== "connected") return;
    try {
      const members = await fetchAllPages("group.members", { group_id: String(groupId) });
      state.groupMembers.set(String(groupId), members);
      const grp = state.groups.get(String(groupId));
      if (grp) grp.member_count = members.length;
      if (state.activeRoomKey === "group:" + groupId) {
        renderInspector();
        renderRoomHeaderOnly();
      }
    } catch (_) {}
  }

  function renderRoomHeaderOnly() {
    if (!state.activeRoomKey) {
      dom.roomHeaderAvatar.hidden = true;
      dom.roomHeaderName.textContent = "Chọn một cuộc trò chuyện";
      dom.roomHeaderBadge.hidden = true;
      dom.roomHeaderSub.textContent = "Nhấn Ctrl+K để tìm nhanh bạn bè hoặc tạo nhóm mới";
      dom.btnRoomSearch.hidden = true;
      dom.btnRoomInvite.hidden = true;
      dom.btnToggleInspector.hidden = true;
      dom.composerShell.hidden = true;
      dom.inspectorPanel.hidden = true;
      return;
    }

    const room = state.rooms.get(state.activeRoomKey);
    const meta = getRoomDisplayMeta(room);
    const pal = Fmt.paletteFor(meta.name);

    dom.roomHeaderAvatar.hidden = false;
    dom.roomHeaderAvatar.className = "avatar" + (meta.isGroup ? " avatar-group" : "");
    dom.roomHeaderAvatar.style.background = pal.bg;
    dom.roomHeaderAvatar.innerHTML =
      Fmt.escapeHtml(Fmt.initialsFor(meta.name)) +
      (!meta.isGroup ? '<span class="presence-dot ' + (meta.online ? "online" : "") + '"></span>' : "");

    dom.roomHeaderName.textContent = meta.name;
    if (meta.isGroup) {
      dom.roomHeaderBadge.hidden = false;
      dom.roomHeaderBadge.textContent = meta.closed
        ? "Đã đóng"
        : (meta.visibility === "public" ? "Công khai" : "Riêng tư");
    } else {
      dom.roomHeaderBadge.hidden = true;
    }
    dom.roomHeaderSub.textContent = meta.sub;

    dom.btnRoomSearch.hidden = false;
    dom.btnToggleInspector.hidden = false;
    dom.btnToggleInspector.classList.toggle("active", state.inspectorOpen);

    const canInvite =
      meta.isGroup &&
      !meta.closed &&
      (meta.visibility === "public" || (state.me && String(meta.ownerId) === String(state.me.user_id)));
    dom.btnRoomInvite.hidden = !canInvite;

    dom.composerShell.hidden = false;
    const isReadOnly = meta.closed;
    dom.composerBox.classList.toggle("disabled", isReadOnly);
    dom.composerTextarea.disabled = isReadOnly;
    dom.btnAttachFile.disabled = isReadOnly;
    dom.btnEmojiPicker.disabled = isReadOnly;
    dom.btnSendMsg.disabled = isReadOnly;
    dom.composerTextarea.placeholder = isReadOnly
      ? "Nhóm này đã được đóng bởi chủ nhóm — chế độ chỉ xem lại tin nhắn cũ."
      : ("Nhắn tin tới " + meta.name + "... (Enter để gửi, Shift+Enter xuống dòng)");

    dom.inspectorPanel.hidden = false;
    dom.inspectorPanel.classList.toggle("collapsed", !state.inspectorOpen);
  }

  function renderRoomHeaderAndStage() {
    renderRoomHeaderOnly();
    if (!state.activeRoomKey) {
      dom.messageListInner.innerHTML =
        '<div class="empty-state" style="margin-top: 12vh;">' +
        '<div class="empty-state-glyph">' + Icons.svg("bolt") + "</div>" +
        "<h3>Không gian trò chuyện sẵn sàng</h3>" +
        "<p>Chọn một người bạn hoặc nhóm ở thanh bên trái, hoặc nhấn Ctrl+K để mở bảng điều khiển nhanh.</p>" +
        '<div style="display:flex; gap:8px; margin-top:8px;">' +
        '<button type="button" class="btn btn-primary btn-sm" id="emptyAddFriendBtn">' + Icons.svg("userPlus", "icon-sm") + '<span>Kết bạn mới</span></button>' +
        '<button type="button" class="btn btn-secondary btn-sm" id="emptyCreateGrpBtn">' + Icons.svg("plus", "icon-sm") + '<span>Tạo nhóm</span></button>' +
        "</div></div>";
      const b1 = $("emptyAddFriendBtn");
      const b2 = $("emptyCreateGrpBtn");
      if (b1) b1.onclick = function () { openModal("friendModal"); };
      if (b2) b2.onclick = function () { openModal("createGroupModal"); };
      return;
    }
    renderMessages({ scrollToBottomIfStuck: true });
    renderInspector();
    renderTypingIndicator();
  }

  function buildMessageRowHtml(msg, prevMsg, room, isLight) {
    if (msg.kind === "system") {
      return (
        '<div class="sys-msg">' +
        Icons.svg("bell", "icon-sm") +
        "<span>" + Fmt.escapeHtml(msg.text) + " · " + Fmt.escapeHtml(Fmt.formatTimeHHMM(msg.created_at)) + "</span>" +
        "</div>"
      );
    }

    const isOwn = state.me && String(msg.sender_id) === String(state.me.user_id);
    const sameSenderAsPrev =
      prevMsg &&
      prevMsg.kind !== "system" &&
      String(prevMsg.sender_id) === String(msg.sender_id) &&
      Fmt.dayKey(prevMsg.created_at) === Fmt.dayKey(msg.created_at) &&
      Math.abs(Number(msg.created_at || 0) - Number(prevMsg.created_at || 0)) < 180000;

    const senderName = isOwn
      ? state.me.username
      : (msg.sender_username || (state.friends.get(String(msg.sender_id)) || {}).username || ("User #" + msg.sender_id));
    const pal = Fmt.paletteFor(senderName);
    const nameColor = isLight ? pal.lightName : pal.darkName;

    const decoded = Fmt.decodeWireText(msg.text);
    const rowId = msg.message_id ? ("msg-" + msg.message_id) : ("cmsg-" + msg.client_msg_id);

    let replyHtml = "";
    if (decoded.reply && decoded.reply.user) {
      replyHtml =
        '<div class="msg-reply-quote" data-jump-msg="' + Fmt.escapeHtml(decoded.reply.id || "") + '">' +
        Icons.svg("reply", "icon-sm") +
        '<div><span class="msg-reply-author">@' + Fmt.escapeHtml(decoded.reply.user) + "</span>" +
        '<span class="msg-reply-snippet">' + Fmt.escapeHtml(decoded.reply.preview || "") + "</span></div></div>";
    }

    let attachHtml = "";
    if (decoded.attachment && decoded.attachment.data) {
      const att = decoded.attachment;
      const isImg = String(att.mime || "").indexOf("image/") === 0 && String(att.data).indexOf("data:image/") === 0;
      const progHtml = msg.status === "sending"
        ? '<div class="msg-progress-bar"><div class="msg-progress-fill" style="width: 68%;"></div></div>'
        : "";
      if (isImg) {
        attachHtml =
          '<div class="msg-attachment">' +
          '<img class="msg-attachment-img" src="' + Fmt.escapeHtml(att.data) + '" alt="' + Fmt.escapeHtml(att.name) + '" />' +
          '<div class="msg-attachment-file">' +
          '<div class="msg-attachment-meta">' +
          '<div class="msg-attachment-name">' + Fmt.escapeHtml(att.name) + "</div>" +
          '<div class="msg-attachment-size">' + Fmt.escapeHtml(Fmt.formatBytes(att.size)) + "</div>" +
          "</div>" +
          '<a class="btn btn-icon" href="' + Fmt.escapeHtml(att.data) + '" download="' + Fmt.escapeHtml(att.name) + '" data-tooltip="Tải ảnh xuống">' +
          Icons.svg("download", "icon-sm") + "</a>" +
          "</div>" + progHtml + "</div>";
      } else {
        attachHtml =
          '<div class="msg-attachment">' +
          '<div class="msg-attachment-file">' +
          Icons.svg("fileText") +
          '<div class="msg-attachment-meta">' +
          '<div class="msg-attachment-name">' + Fmt.escapeHtml(att.name) + "</div>" +
          '<div class="msg-attachment-size">' + Fmt.escapeHtml(Fmt.formatBytes(att.size)) + "</div>" +
          "</div>" +
          '<a class="btn btn-icon" href="' + Fmt.escapeHtml(att.data) + '" download="' + Fmt.escapeHtml(att.name) + '" data-tooltip="Lưu tệp">' +
          Icons.svg("download", "icon-sm") + "</a>" +
          "</div>" + progHtml + "</div>";
      }
    }

    let statusHtml = "";
    if (isOwn) {
      if (msg.status === "sending" || msg.status === "queued") {
        statusHtml = Icons.svg("clock") + '<span>' + (msg.status === "queued" ? "Chờ mạng..." : "Đang gửi...") + "</span>";
      } else if (msg.status === "failed") {
        statusHtml =
          Icons.svg("alert") +
          '<span>Chưa gửi được</span>' +
          '<button type="button" class="msg-retry-btn" data-retry-cid="' + Fmt.escapeHtml(msg.client_msg_id) + '">Gửi lại</button>';
      } else if (msg.status === "delivered" || Number(msg.delivered_at || 0) > 0) {
        statusHtml = '<span class="msg-status-delivered" style="display:inline-flex;align-items:center;gap:3px;">' + Icons.svg("checkDouble") + "<span>Đã nhận</span></span>";
      } else {
        statusHtml = Icons.svg("check") + "<span>Đã gửi</span>";
      }
    }

    const msgKeyAttr = Fmt.escapeHtml(msg.message_id || msg.client_msg_id || "");

    return (
      '<div class="msg-row ' +
      (isOwn ? "own" : "peer") +
      (sameSenderAsPrev ? " grouped" : "") +
      (msg.status === "failed" ? " failed" : "") +
      (msg.animate ? " animate-in" : "") +
      '" id="' + Fmt.escapeHtml(rowId) + '" data-msg-ref="' + msgKeyAttr + '">' +
      (!isOwn
        ? '<div class="msg-avatar-slot">' +
          (!sameSenderAsPrev
            ? '<div class="avatar avatar-sm" style="background:' + pal.bg + '">' + Fmt.escapeHtml(Fmt.initialsFor(senderName)) + "</div>"
            : "") +
          "</div>"
        : "") +
      '<div class="msg-col">' +
      (!isOwn && !sameSenderAsPrev && room.scope === "group"
        ? '<div class="msg-sender-line"><span class="msg-sender-name" style="color:' + nameColor + '">' + Fmt.escapeHtml(senderName) + "</span></div>"
        : "") +
      '<div class="msg-bubble">' +
      '<div class="msg-hover-bar">' +
      '<button type="button" class="msg-hover-btn" data-reply-ref="' + msgKeyAttr + '" data-tooltip="Trả lời">' + Icons.svg("reply", "icon-sm") + "</button>" +
      '<button type="button" class="msg-hover-btn" data-copy-ref="' + msgKeyAttr + '" data-tooltip="Sao chép">' + Icons.svg("copy", "icon-sm") + "</button>" +
      "</div>" +
      replyHtml +
      attachHtml +
      (decoded.text ? Fmt.renderRichTextHtml(decoded.text) : "") +
      "</div>" +
      '<div class="msg-meta" data-tooltip="' + Fmt.escapeHtml(Fmt.formatFullDateTime(msg.created_at)) + '">' +
      "<span>" + Fmt.escapeHtml(Fmt.formatTimeHHMM(msg.created_at)) + "</span>" +
      statusHtml +
      "</div>" +
      "</div>" +
      "</div>"
    );
  }

  function renderMessages(opts) {
    const options = opts || {};
    if (!state.activeRoomKey) return;
    const room = state.rooms.get(state.activeRoomKey);
    if (!room) return;

    const vp = dom.messageViewport;
    const prevScrollHeight = vp.scrollHeight;
    const prevScrollTop = vp.scrollTop;

    if (room.historyLoading && room.messages.length === 0) {
      dom.messageListInner.innerHTML =
        '<div style="display:flex;flex-direction:column;gap:14px;padding:12px 0;">' +
        '<div style="display:flex;gap:10px;align-items:center;"><div class="skeleton" style="width:32px;height:32px;border-radius:50%;"></div><div class="skeleton" style="width:240px;height:44px;border-radius:12px;"></div></div>' +
        '<div style="display:flex;gap:10px;justify-content:flex-end;"><div class="skeleton" style="width:210px;height:40px;border-radius:12px;"></div></div>' +
        '<div style="display:flex;gap:10px;align-items:center;"><div class="skeleton" style="width:32px;height:32px;border-radius:50%;"></div><div class="skeleton" style="width:290px;height:52px;border-radius:12px;"></div></div>' +
        "</div>";
      return;
    }

    const q = state.roomSearchOpen ? state.roomSearchQuery.trim().toLowerCase() : "";
    const sourceMsgs = room.messages.filter(function (m) {
      if (m.hiddenLocal) return false;
      if (!q) return true;
      return String(m.text || "").toLowerCase().indexOf(q) !== -1 ||
             String(m.sender_username || "").toLowerCase().indexOf(q) !== -1;
    });

    if (state.roomSearchOpen) {
      dom.roomSearchCount.textContent = q ? (sourceMsgs.length + " kết quả") : "";
    }

    if (sourceMsgs.length === 0) {
      const meta = getRoomDisplayMeta(room);
      dom.messageListInner.innerHTML =
        '<div class="empty-state" style="margin-top: 8vh;">' +
        '<div class="empty-state-glyph">' + Icons.svg(q ? "search" : "messageSquare") + "</div>" +
        "<h3>" + (q ? "Không tìm thấy tin nhắn phù hợp" : ("Bắt đầu trò chuyện cùng " + Fmt.escapeHtml(meta.name))) + "</h3>" +
        "<p>" + (q ? "Hãy thử một từ khóa khác hoặc xóa bộ lọc tìm kiếm." : "Mọi tin nhắn đều hỗ trợ định dạng mã nguồn ```code```, biểu tượng cảm xúc, trích dẫn trả lời và đính kèm gọn nhẹ.") + "</p>" +
        "</div>";
      return;
    }

    /* Virtualization slice cho danh sách tin nhắn dài (> 90 tin) */
    const total = sourceMsgs.length;
    let startIdx = 0;
    let endIdx = total;
    let topPad = 0;
    let bottomPad = 0;

    if (total > VIRTUAL_THRESHOLD && !q) {
      if (options.scrollToBottomIfStuck && state.stickToBottom) {
        startIdx = Math.max(0, total - VIRTUAL_WINDOW);
        state.virtualStart = startIdx;
      } else {
        startIdx = Math.max(0, Math.min(state.virtualStart, total - VIRTUAL_WINDOW));
      }
      endIdx = Math.min(total, startIdx + VIRTUAL_WINDOW);
      topPad = startIdx * VIRTUAL_EST_ROW_PX;
      bottomPad = (total - endIdx) * VIRTUAL_EST_ROW_PX;
    }

    const isLight = effectiveTheme() === "light";
    let html = "";

    if (room.scope === "direct" && room.hasMoreHistory && startIdx === 0) {
      html +=
        '<div class="history-load-row">' +
        '<button type="button" class="btn btn-secondary btn-sm" id="btnLoadMoreHistory">' +
        Icons.svg("history", "icon-sm") +
        "<span>Tải thêm lịch sử tin nhắn</span></button></div>";
    }

    if (topPad > 0) {
      html += '<div style="height:' + topPad + 'px;flex-shrink:0;" aria-hidden="true"></div>';
    }

    let lastDay = startIdx > 0 ? Fmt.dayKey(sourceMsgs[startIdx - 1].created_at) : "";
    for (let i = startIdx; i < endIdx; i++) {
      const m = sourceMsgs[i];
      const prev = i > 0 ? sourceMsgs[i - 1] : null;
      const dKey = Fmt.dayKey(m.created_at);
      if (dKey !== lastDay) {
        html += '<div class="msg-divider"><span>' + Fmt.escapeHtml(Fmt.formatDateDivider(m.created_at)) + "</span></div>";
        lastDay = dKey;
      }
      if (room.firstUnreadId && String(m.message_id) === String(room.firstUnreadId)) {
        html += '<div class="msg-divider unread-divider"><span>Tin nhắn mới</span></div>';
      }
      html += buildMessageRowHtml(m, prev, room, isLight);
      m.animate = false;
    }

    if (bottomPad > 0) {
      html += '<div style="height:' + bottomPad + 'px;flex-shrink:0;" aria-hidden="true"></div>';
    }

    dom.messageListInner.innerHTML = html;

    const btnMore = $("btnLoadMoreHistory");
    if (btnMore) {
      btnMore.onclick = function () {
        loadDirectHistory(room, true);
      };
    }

    if (options.scrollToBottomIfStuck && state.stickToBottom) {
      vp.scrollTop = vp.scrollHeight;
      dom.btnScrollBottom.hidden = true;
    } else if (options.preserveScroll) {
      const delta = vp.scrollHeight - prevScrollHeight;
      vp.scrollTop = prevScrollTop + (delta > 0 && prevScrollTop > 40 ? delta : 0);
    }
  }

  /* ========================================================================
     Sending, Retrying, Reply & Attachments
     ======================================================================== */
  function autoResizeTextarea() {
    const ta = dom.composerTextarea;
    ta.style.height = "auto";
    ta.style.height = Math.min(150, Math.max(28, ta.scrollHeight)) + "px";
  }

  function updateComposerByteCounter() {
    const encoded = Fmt.encodeWireText({
      text: dom.composerTextarea.value,
      reply: state.stagingReply,
      attachment: state.stagingAttachment
    });
    if (encoded.bytes > 1800 || state.stagingAttachment) {
      dom.byteCounterLabel.textContent = encoded.bytes + " / " + Fmt.MAX_WIRE_TEXT_BYTES + " B";
      dom.byteCounterLabel.style.color = encoded.bytes > Fmt.MAX_WIRE_TEXT_BYTES ? "var(--color-danger)" : "var(--neutral-9)";
    } else {
      dom.byteCounterLabel.textContent = "";
    }
  }

  function setStagingReply(msg) {
    if (!msg) {
      state.stagingReply = null;
      dom.composerReplyBar.hidden = true;
    } else {
      const sender =
        state.me && String(msg.sender_id) === String(state.me.user_id)
          ? state.me.username
          : (msg.sender_username || "user");
      const snippet = Fmt.previewPlainText(msg.text).slice(0, 90);
      state.stagingReply = {
        id: String(msg.message_id || msg.client_msg_id || ""),
        user: sender,
        preview: snippet
      };
      dom.composerReplyBar.hidden = false;
      dom.composerReplyText.textContent = "Đang trả lời @" + sender + ": " + snippet;
      dom.composerTextarea.focus();
    }
    updateComposerByteCounter();
  }

  function setStagingAttachment(att) {
    state.stagingAttachment = att || null;
    if (!att) {
      dom.composerAttachmentBar.hidden = true;
      dom.fileInput.value = "";
    } else {
      dom.composerAttachmentBar.hidden = false;
      dom.composerAttachText.textContent = att.name + " (" + Fmt.formatBytes(att.size) + " · sẵn sàng gửi)";
    }
    updateComposerByteCounter();
  }

  async function sendCurrentMessage() {
    if (!state.activeRoomKey || !state.me) return;
    const room = state.rooms.get(state.activeRoomKey);
    if (!room) return;
    const meta = getRoomDisplayMeta(room);
    if (meta.closed) return;

    const rawInput = dom.composerTextarea.value;
    if (!rawInput.trim() && !state.stagingAttachment) return;

    const encoded = Fmt.encodeWireText({
      text: rawInput,
      reply: state.stagingReply,
      attachment: state.stagingAttachment
    });

    if (!encoded.ok) {
      showToast(
        "error",
        "Nội dung vượt giới hạn 4.096 byte",
        "Hiện tại gói tin dài " + encoded.bytes + " byte. Vui lòng rút gọn bớt văn bản hoặc gỡ tệp đính kèm."
      );
      return;
    }

    const clientMsgId = Fmt.generateClientMsgId();
    const isOnline = Bridge.getState().state === "connected" && state.socketAuthed;
    const optimisticMsg = {
      message_id: null,
      client_msg_id: clientMsgId,
      sender_id: String(state.me.user_id),
      sender_username: state.me.username,
      text: encoded.wire,
      created_at: Date.now(),
      status: isOnline ? "sending" : "queued"
    };

    dom.composerTextarea.value = "";
    room.draft = "";
    room.firstUnreadId = null;
    setStagingReply(null);
    setStagingAttachment(null);
    autoResizeTextarea();
    updateComposerByteCounter();

    state.stickToBottom = true;
    const storedMsg = upsertMessage(room, optimisticMsg, { animate: true });
    renderMessages({ scrollToBottomIfStuck: true });
    renderSidebar();
    scheduleSaveLocalHistory();

    if (!isOnline) {
      showToast("warning", "Đang chờ kết nối lại", "Tin nhắn đã được giữ trong hàng đợi và sẽ tự động gửi khi có mạng.");
      return;
    }

    await dispatchOutgoingMessage(room, storedMsg);
  }

  async function dispatchOutgoingMessage(room, msgObj) {
    msgObj.status = "sending";
    let targetMsg = upsertMessage(room, msgObj);
    if (state.activeRoomKey === room.key) {
      renderMessages({ preserveScroll: true });
    }

    try {
      const reqType = room.scope === "direct" ? "direct.send" : "group.send";
      const reqPayload =
        room.scope === "direct"
          ? { recipient_user_id: String(room.targetId), client_msg_id: targetMsg.client_msg_id, text: targetMsg.text }
          : { group_id: String(room.targetId), client_msg_id: targetMsg.client_msg_id, text: targetMsg.text };

      const res = await Bridge.request(reqType, reqPayload);
      const patch = {
        client_msg_id: targetMsg.client_msg_id,
        message_id: String(res.message_id),
        status: "sent"
      };
      if (res.created_at) patch.created_at = Number(res.created_at);
      targetMsg = upsertMessage(room, patch);
      rememberDedup(room.scope, res.message_id);
      Sound.playSent(state.settings.soundEnabled);
    } catch (err) {
      targetMsg = upsertMessage(room, {
        client_msg_id: targetMsg.client_msg_id,
        status: "failed",
        errorText: Fmt.friendlyError(err)
      });
      showToast("error", "Không gửi được tin nhắn", targetMsg.errorText);
    }

    sortRoomMessages(room);
    if (state.activeRoomKey === room.key) {
      renderMessages({ scrollToBottomIfStuck: true });
    }
    renderSidebar();
    scheduleSaveLocalHistory();
  }

  function flushQueuedMessagesOnReconnect() {
    if (!state.me || Bridge.getState().state !== "connected") return;
    state.rooms.forEach(function (room) {
      room.messages.forEach(function (m) {
        if (m.status === "queued") {
          dispatchOutgoingMessage(room, m);
        }
      });
    });
  }

  /* ========================================================================
     Inspector Panel (Group Members, Roles, Owner Actions & DM Profile)
     ======================================================================== */
  function renderInspector() {
    if (!state.activeRoomKey || !state.inspectorOpen) return;
    const room = state.rooms.get(state.activeRoomKey);
    if (!room) return;
    const meta = getRoomDisplayMeta(room);
    const pal = Fmt.paletteFor(meta.name);

    if (room.scope === "direct") {
      dom.inspectorTitle.textContent = "Hồ sơ người dùng";
      const isFriend = state.friends.has(room.targetId);
      dom.inspectorBody.innerHTML =
        '<div class="inspector-summary-card">' +
        '<div class="avatar avatar-lg" style="background:' + pal.bg + '">' +
        Fmt.escapeHtml(Fmt.initialsFor(meta.name)) +
        '<span class="presence-dot ' + (meta.online ? "online" : "") + '"></span></div>' +
        '<h4 class="inspector-room-name">@' + Fmt.escapeHtml(meta.name) + "</h4>" +
        '<span class="inspector-room-meta">' + (meta.online ? "Đang trực tuyến" : "Ngoại tuyến") + " · ID #" + Fmt.escapeHtml(room.targetId) + "</span>" +
        "</div>" +
        '<div style="display:flex;flex-direction:column;gap:8px;">' +
        '<button type="button" class="btn btn-secondary" id="inspSearchBtn">' + Icons.svg("search", "icon-sm") + "<span>Tìm tin nhắn trong hội thoại</span></button>" +
        (isFriend
          ? '<button type="button" class="btn btn-danger" id="inspRemoveFriendBtn">' + Icons.svg("userMinus", "icon-sm") + "<span>Hủy kết bạn</span></button>"
          : "") +
        "</div>";

      const sBtn = $("inspSearchBtn");
      if (sBtn) sBtn.onclick = function () { toggleRoomSearch(true); };
      const rBtn = $("inspRemoveFriendBtn");
      if (rBtn) {
        rBtn.onclick = async function () {
          try {
            await Bridge.request("friend.remove", { friend_user_id: room.targetId });
            state.friends.delete(room.targetId);
            showToast("success", "Đã hủy kết bạn", "Lịch sử tin nhắn cũ vẫn được giữ lại.");
            renderSidebar();
            renderRoomHeaderAndStage();
          } catch (err) {
            showToast("error", "Không thể hủy kết bạn", Fmt.friendlyError(err));
          }
        };
      }
      return;
    }

    dom.inspectorTitle.textContent = "Thành viên nhóm";
    const grp = state.groups.get(room.targetId);
    const members = state.groupMembers.get(room.targetId) || [];
    const amOwner = grp && state.me && String(grp.owner_user_id) === String(state.me.user_id);

    let memberRows = "";
    members.forEach(function (mem) {
      const mPal = Fmt.paletteFor(mem.username);
      const isMe = state.me && String(mem.user_id) === String(state.me.user_id);
      const fr = state.friends.get(String(mem.user_id));
      const isOnline = isMe || (fr ? fr.online : false);
      const isOwnerRole = mem.role === "owner" || (grp && String(mem.user_id) === String(grp.owner_user_id));

      memberRows +=
        '<div class="member-row" data-member-uid="' + Fmt.escapeHtml(mem.user_id) + '" data-member-uname="' + Fmt.escapeHtml(mem.username) + '">' +
        '<div class="member-left">' +
        '<div class="avatar avatar-sm" style="background:' + mPal.bg + '">' +
        Fmt.escapeHtml(Fmt.initialsFor(mem.username)) +
        '<span class="presence-dot ' + (isOnline ? "online" : "") + '"></span></div>' +
        '<span class="member-name">' +
        "<span>" + Fmt.escapeHtml(mem.username) + (isMe ? " (bạn)" : "") + "</span>" +
        (isOwnerRole ? '<span class="owner-crown" data-tooltip="Chủ nhóm">' + Icons.svg("crown", "icon-sm") + "</span>" : "") +
        "</span></div>" +
        (amOwner && !isMe && !meta.closed
          ? '<button type="button" class="btn btn-icon" style="width:26px;height:26px;" data-member-menu="' + Fmt.escapeHtml(mem.user_id) + '" data-tooltip="Quản lý thành viên">' + Icons.svg("settings", "icon-sm") + "</button>"
          : "") +
        "</div>";
    });

    const canInvite =
      !meta.closed &&
      (meta.visibility === "public" || amOwner);

    dom.inspectorBody.innerHTML =
      '<div class="inspector-summary-card">' +
      '<div class="avatar avatar-lg avatar-group" style="background:' + pal.bg + '">' + Fmt.escapeHtml(Fmt.initialsFor(meta.name)) + "</div>" +
      '<h4 class="inspector-room-name">' + Fmt.escapeHtml(meta.name) + "</h4>" +
      '<span class="inspector-room-meta">Mã nhóm #' + Fmt.escapeHtml(room.targetId) + " · " + Fmt.escapeHtml(meta.sub) + "</span>" +
      (canInvite
        ? '<button type="button" class="btn btn-secondary btn-sm" id="inspInviteBtn" style="margin-top:4px;width:100%;">' + Icons.svg("userPlus", "icon-sm") + "<span>Mời thành viên</span></button>"
        : "") +
      "</div>" +
      (!meta.closed
        ? '<div><div class="field-label" style="margin-bottom:6px;">Danh sách thành viên (' + (members.length || meta.memberCount) + "/50)</div>" +
          '<div class="member-list">' + (memberRows || '<span style="font-size:var(--text-xs);color:var(--neutral-9);">Đang tải danh sách...</span>') + "</div></div>" +
          '<div style="margin-top:auto;padding-top:12px;border-top:1px solid var(--border-subtle);">' +
          '<button type="button" class="btn btn-danger" style="width:100%;" id="inspLeaveGroupBtn">' +
          Icons.svg("logOut", "icon-sm") +
          "<span>" + (amOwner ? "Rời & Đóng nhóm" : "Rời khỏi nhóm") + "</span></button>" +
          (amOwner ? '<p style="margin:6px 0 0;font-size:11px;color:var(--neutral-9);">Mẹo: Chuyển quyền chủ nhóm cho thành viên khác trước nếu bạn muốn giữ nhóm hoạt động.</p>' : "") +
          "</div>"
        : '<div class="empty-state" style="padding:16px 8px;"><p>Nhóm này đã đóng khi chủ nhóm rời đi. Bạn vẫn có thể đọc và tìm kiếm toàn bộ tin nhắn đã lưu.</p></div>');

    const invBtn = $("inspInviteBtn");
    if (invBtn) {
      invBtn.onclick = function () {
        openGroupInviteModal(room.targetId);
      };
    }

    const leaveBtn = $("inspLeaveGroupBtn");
    if (leaveBtn) {
      leaveBtn.onclick = async function () {
        try {
          const res = await Bridge.request("group.leave", { group_id: room.targetId });
          if (res.closed) {
            if (grp) grp.closed = true;
            addSystemMessage(room.key, "Bạn đã rời nhóm và đóng nhóm #" + room.targetId + ".", Date.now());
          } else {
            state.groups.delete(room.targetId);
            state.rooms.delete(room.key);
            state.activeRoomKey = null;
          }
          showToast("success", res.closed ? "Đã đóng nhóm" : "Đã rời nhóm", meta.name);
          renderSidebar();
          renderRoomHeaderAndStage();
        } catch (err) {
          showToast("error", "Không thể rời nhóm", Fmt.friendlyError(err));
        }
      };
    }

    dom.inspectorBody.querySelectorAll("[data-member-menu]").forEach(function (btn) {
      btn.addEventListener("click", function (e) {
        e.stopPropagation();
        const uid = btn.getAttribute("data-member-menu");
        const mem = members.find(function (x) { return String(x.user_id) === String(uid); });
        if (!mem) return;
        const rect = btn.getBoundingClientRect();
        openContextMenu(rect.left - 140, rect.bottom + 4, [
          {
            icon: "crown",
            label: "Chuyển quyền chủ nhóm cho @" + mem.username,
            action: async function () {
              try {
                await Bridge.request("group.owner.transfer", {
                  group_id: room.targetId,
                  new_owner_user_id: String(uid)
                });
                if (grp) grp.owner_user_id = String(uid);
                showToast("success", "Đã chuyển quyền chủ nhóm", "@" + mem.username + " hiện là chủ nhóm.");
                loadGroupMembers(room.targetId);
              } catch (err) {
                showToast("error", "Không thể chuyển quyền", Fmt.friendlyError(err));
              }
            }
          },
          { sep: true },
          {
            icon: "trash",
            danger: true,
            label: "Xóa @" + mem.username + " khỏi nhóm",
            action: async function () {
              try {
                await Bridge.request("group.member.remove", {
                  group_id: room.targetId,
                  member_user_id: String(uid)
                });
                showToast("success", "Đã xóa thành viên", "@" + mem.username + " đã rời nhóm.");
                loadGroupMembers(room.targetId);
              } catch (err) {
                showToast("error", "Không thể xóa thành viên", Fmt.friendlyError(err));
              }
            }
          }
        ]);
      });
    });
  }

  /* ========================================================================
     Server Push Event Handling (Realtime Sync + Auto-ACK + Notifications)
     ======================================================================== */
  function triggerPeerActivity(roomKey, username) {
    if (state.peerActivityTimers.has(roomKey)) {
      clearTimeout(state.peerActivityTimers.get(roomKey).timer);
    }
    const timer = setTimeout(function () {
      state.peerActivityTimers.delete(roomKey);
      if (state.activeRoomKey === roomKey) renderTypingIndicator();
    }, 2200);
    state.peerActivityTimers.set(roomKey, { username: username, timer: timer });
    if (state.activeRoomKey === roomKey) renderTypingIndicator();
  }

  function renderTypingIndicator() {
    if (!state.activeRoomKey || !state.peerActivityTimers.has(state.activeRoomKey)) {
      dom.typingIndicator.hidden = true;
      return;
    }
    const info = state.peerActivityTimers.get(state.activeRoomKey);
    dom.typingIndicator.hidden = false;
    dom.typingText.textContent = "@" + info.username + " vừa tương tác trực tuyến...";
  }

  function handleServerPushEvent(pkt) {
    const type = pkt.type;
    const d = pkt.data || {};

    if (type === "client.warning") {
      showToast("warning", "Thông báo đường truyền", d.message);
      return;
    }

    if (type === "protocol.error") {
      showToast("error", "Lỗi giao thức", Fmt.friendlyError(d));
      return;
    }

    if (type === "server.shutdown") {
      showToast("warning", "Máy chủ bảo trì", "Máy chủ đang dừng có kiểm soát, ứng dụng sẽ tự kết nối lại.");
      return;
    }

    if (!state.me) return;

    if (type === "direct.message") {
      const mid = String(d.message_id);
      const isDup = rememberDedup("direct", mid);
      Bridge.queueDeliveryAck("direct", mid);
      if (isDup) return;

      const sender = d.sender || {};
      const peerId = String(sender.user_id);
      const room = ensureRoom("direct", peerId);

      const isCurrent = state.activeRoomKey === room.key;
      if (!isCurrent || !state.stickToBottom) {
        room.unreadCount++;
        if (!room.firstUnreadId) room.firstUnreadId = mid;
      }

      upsertMessage(room, {
        message_id: mid,
        client_msg_id: d.client_msg_id,
        sender_id: peerId,
        sender_username: sender.username,
        recipient_id: String(d.recipient_user_id || state.me.user_id),
        text: d.text,
        created_at: Number(d.created_at || Date.now()),
        status: "delivered"
      }, { animate: true });

      Sound.playIncoming(state.settings.soundEnabled);
      if (state.settings.notifyEnabled) {
        Bridge.notifyDesktop("@" + (sender.username || "Bạn bè"), Fmt.previewPlainText(d.text), false);
      }

      if (isCurrent) {
        renderMessages({ scrollToBottomIfStuck: true });
        if (!state.stickToBottom) {
          dom.scrollBottomBadge.hidden = false;
          dom.scrollBottomBadge.textContent = String(room.unreadCount);
        }
      }
      renderSidebar();
      updateWindowBadgeTitle();
      return;
    }

    if (type === "group.message") {
      const mid = String(d.message_id);
      const isDup = rememberDedup("group", mid);
      Bridge.queueDeliveryAck("group", mid);
      if (isDup) return;

      const gid = String(d.group_id);
      if (!state.groups.has(gid) && d.group_name) {
        state.groups.set(gid, {
          group_id: gid,
          name: d.group_name,
          visibility: "private",
          owner_user_id: "0",
          member_count: 1,
          closed: false
        });
        syncAllServerLists();
      }
      const room = ensureRoom("group", gid);
      const sender = d.sender || {};

      const isCurrent = state.activeRoomKey === room.key;
      if (!isCurrent || !state.stickToBottom) {
        room.unreadCount++;
        if (!room.firstUnreadId) room.firstUnreadId = mid;
      }

      upsertMessage(room, {
        message_id: mid,
        client_msg_id: d.client_msg_id,
        sender_id: String(sender.user_id || "0"),
        sender_username: sender.username || "member",
        text: d.text,
        created_at: Number(d.created_at || Date.now()),
        status: "delivered"
      }, { animate: true });

      Sound.playIncoming(state.settings.soundEnabled);
      if (state.settings.notifyEnabled) {
        Bridge.notifyDesktop(
          (d.group_name || "Nhóm") + " · @" + (sender.username || "member"),
          Fmt.previewPlainText(d.text),
          false
        );
      }

      if (isCurrent) {
        renderMessages({ scrollToBottomIfStuck: true });
        if (!state.stickToBottom) {
          dom.scrollBottomBadge.hidden = false;
          dom.scrollBottomBadge.textContent = String(room.unreadCount);
        }
      }
      renderSidebar();
      updateWindowBadgeTitle();
      scheduleSaveLocalHistory();
      return;
    }

    if (type === "delivery.receipt") {
      const scope = String(d.scope || "");
      const mid = String(d.message_id || "");
      const deliveredAt = Number(d.delivered_at || Date.now());
      if (!mid || (scope !== "direct" && scope !== "group")) return;

      let touchedActive = false;
      let changedAny = false;
      state.rooms.forEach(function (room) {
        if (room.scope !== scope) return;
        if (scope === "direct" && d.recipient_user_id && String(room.targetId) !== String(d.recipient_user_id)) {
          return;
        }
        const idx = room.messages.findIndex(function (m) {
          return m.message_id && String(m.message_id) === mid &&
                 String(m.sender_id) === String(state.me.user_id);
        });
        if (idx !== -1) {
          const prev = room.messages[idx];
          room.messages[idx] = Object.assign({}, prev, {
            status: "delivered",
            delivered_at: Number(prev.delivered_at || 0) > 0 ? Number(prev.delivered_at) : deliveredAt,
            animate: false
          });
          changedAny = true;
          if (state.activeRoomKey === room.key) {
            touchedActive = true;
          }
        }
      });

      if (touchedActive) {
        renderMessages({ preserveScroll: true });
      }
      if (changedAny) {
        scheduleSaveLocalHistory();
      }
      return;
    }

    if (type === "presence.changed") {
      const uid = String(d.user_id);
      const fr = state.friends.get(uid);
      if (fr) {
        fr.online = Boolean(d.online);
        if (d.online) triggerPeerActivity("dm:" + uid, fr.username);
        renderSidebar();
        if (state.activeRoomKey === "dm:" + uid) {
          renderRoomHeaderOnly();
          renderInspector();
        } else if (state.activeRoomKey && state.activeRoomKey.indexOf("group:") === 0) {
          renderInspector();
        }
      }
      return;
    }

    if (type === "friend.request.received") {
      const req = d.request || d;
      state.incomingFriendReqs.push(req);
      const uname = (req.sender || req.from || {}).username || "Người dùng";
      showToast("info", "Lời mời kết bạn mới", "@" + uname + " vừa gửi lời mời kết bạn.");
      Sound.playIncoming(state.settings.soundEnabled);
      renderSidebar();
      updateWindowBadgeTitle();
      return;
    }

    if (type === "friend.request.resolved") {
      const rid = String(d.friend_request_id);
      state.incomingFriendReqs = state.incomingFriendReqs.filter(function (r) { return String(r.friend_request_id) !== rid; });
      state.outgoingFriendReqs = state.outgoingFriendReqs.filter(function (r) { return String(r.friend_request_id) !== rid; });
      renderOutgoingFriendRequests();
      renderSidebar();
      updateWindowBadgeTitle();
      return;
    }

    if (type === "friend.changed") {
      const fr = d.friend || {};
      const uid = String(fr.user_id);
      if (d.action === "added") {
        state.friends.set(uid, { user_id: uid, username: fr.username, online: Boolean(fr.online) });
        ensureRoom("direct", uid);
        showToast("success", "Đã trở thành bạn bè", "Bạn và @" + fr.username + " hiện có thể nhắn tin trực tiếp.");
      } else if (d.action === "removed") {
        state.friends.delete(uid);
      }
      renderSidebar();
      if (state.activeRoomKey === "dm:" + uid) renderRoomHeaderAndStage();
      return;
    }

    if (type === "group.invite.received") {
      const inv = d.invitation || d;
      const invId = String(inv.invitation_id);
      if (!state.groupInvites.some(function (x) { return String(x.invitation_id) === invId; })) {
        state.groupInvites.push(inv);
      }
      showToast("info", "Lời mời vào nhóm mới", "Bạn được mời vào nhóm \"" + (inv.group_name || inv.group_id) + "\".");
      Sound.playIncoming(state.settings.soundEnabled);
      renderSidebar();
      updateWindowBadgeTitle();
      return;
    }

    if (type === "group.invite.resolved") {
      const invId = String(d.invitation_id);
      state.groupInvites = state.groupInvites.filter(function (x) { return String(x.invitation_id) !== invId; });
      renderSidebar();
      updateWindowBadgeTitle();
      return;
    }

    if (type === "group.member.changed") {
      const gid = String(d.group_id);
      const u = d.user || {};
      const grp = state.groups.get(gid);
      if (grp && d.member_count != null) grp.member_count = Number(d.member_count);

      if (String(u.user_id) === String(state.me.user_id) && (d.action === "removed" || d.action === "left")) {
        state.groups.delete(gid);
        state.rooms.delete("group:" + gid);
        if (d.action === "removed") {
          showToast("warning", "Đã rời nhóm", "Bạn đã được đưa ra khỏi nhóm #" + gid + ".");
        }
        if (state.activeRoomKey === "group:" + gid) {
          state.activeRoomKey = null;
          renderRoomHeaderAndStage();
        }
        renderSidebar();
        return;
      }

      if (!grp) {
        syncAllServerLists();
      }

      const verb =
        d.action === "joined" ? "đã tham gia nhóm." :
        d.action === "removed" ? "đã được mời rời nhóm." : "đã rời nhóm.";
      addSystemMessage("group:" + gid, "@" + (u.username || "Thành viên") + " " + verb, Date.now());
      renderSidebar();
      if (state.activeRoomKey === "group:" + gid) {
        renderRoomHeaderOnly();
        loadGroupMembers(gid);
      }
      return;
    }

    if (type === "group.owner.changed") {
      const gid = String(d.group_id);
      const grp = state.groups.get(gid);
      if (grp) {
        grp.owner_user_id = String(d.new_owner_user_id);
      } else {
        syncAllServerLists();
      }
      addSystemMessage("group:" + gid, "Quyền chủ nhóm đã được chuyển cho thành viên #" + d.new_owner_user_id + ".", d.at || Date.now());
      renderSidebar();
      if (state.activeRoomKey === "group:" + gid) {
        loadGroupMembers(gid);
        renderRoomHeaderOnly();
        renderInspector();
      }
      return;
    }

    if (type === "group.closed") {
      const gid = String(d.group_id);
      const grp = state.groups.get(gid) || {
        group_id: gid,
        name: d.group_name || ("Nhóm #" + gid),
        visibility: "private",
        owner_user_id: String(d.by_user_id || "0"),
        member_count: 0
      };
      grp.closed = true;
      state.groups.set(gid, grp);
      addSystemMessage("group:" + gid, "Nhóm \"" + grp.name + "\" đã được đóng bởi chủ nhóm.", d.at || Date.now());
      showToast("warning", "Nhóm đã đóng", "\"" + grp.name + "\" chuyển sang chế độ chỉ đọc.");
      if (state.activeRoomKey === "group:" + gid) {
        renderRoomHeaderAndStage();
      }
      renderSidebar();
    }
  }

  /* ========================================================================
     Modals, Command Palette (Ctrl+K) & Keyboard Shortcuts
     ======================================================================== */
  function openModal(id) {
    const el = $(id);
    if (!el) return;
    el.hidden = false;
    if (id === "friendModal") {
      renderOutgoingFriendRequests();
      setTimeout(function () { dom.addFriendInput.focus(); }, 30);
    } else if (id === "createGroupModal") {
      setTimeout(function () { dom.groupNameInput.focus(); }, 30);
    } else if (id === "cmdkModal") {
      dom.cmdkInput.value = "";
      renderCmdKResults("");
      setTimeout(function () { dom.cmdkInput.focus(); }, 20);
    }
  }

  function closeModal(id) {
    const el = $(id);
    if (el) el.hidden = true;
  }

  function closeAllOverlays() {
    closeContextMenu();
    dom.emojiPopover.hidden = true;
    ["cmdkModal", "friendModal", "createGroupModal", "groupInviteModal", "settingsModal"].forEach(closeModal);
  }

  function openGroupInviteModal(defaultGroupId) {
    dom.inviteGroupIdInput.value = defaultGroupId ? String(defaultGroupId) : "";
    dom.inviteUsernameInput.value = "";
    dom.groupInviteError.textContent = "";

    const friendChips = Array.from(state.friends.values()).map(function (fr) {
      return (
        '<button type="button" class="btn btn-secondary btn-sm" data-pick-invitee="' + Fmt.escapeHtml(fr.username) + '">' +
        "@" + Fmt.escapeHtml(fr.username) + "</button>"
      );
    }).join("");
    dom.quickInviteFriends.innerHTML = friendChips;
    openModal("groupInviteModal");
    setTimeout(function () { dom.inviteUsernameInput.focus(); }, 30);
  }

  function renderOutgoingFriendRequests() {
    if (!dom.outgoingRequestsList) return;
    if (state.outgoingFriendReqs.length === 0) {
      dom.outgoingRequestsList.innerHTML =
        '<span style="font-size:var(--text-xs);color:var(--neutral-9);">Chưa có lời mời đang chờ phản hồi.</span>';
      return;
    }
    dom.outgoingRequestsList.innerHTML = state.outgoingFriendReqs.map(function (req) {
      const recip = (req.recipient || {}).username || ("User #" + req.friend_request_id);
      return (
        '<div style="display:flex;align-items:center;justify-content:space-between;padding:6px 10px;border-radius:var(--radius-xs);background:var(--neutral-3);font-size:var(--text-xs);">' +
        "<span>Đang chờ <strong>@" + Fmt.escapeHtml(recip) + "</strong> xác nhận</span>" +
        '<span class="badge badge-subtle">Pending</span></div>'
      );
    }).join("");
  }

  function renderCmdKResults(query) {
    const q = String(query || "").trim().toLowerCase();
    const list = [];

    state.friends.forEach(function (fr) {
      if (!q || fr.username.toLowerCase().indexOf(q) !== -1) {
        list.push({
          icon: "messageSquare",
          label: "@" + fr.username,
          sub: fr.online ? "Bạn bè · Trực tuyến" : "Bạn bè · Ngoại tuyến",
          run: function () { selectRoom("dm:" + fr.user_id); }
        });
      }
    });

    state.groups.forEach(function (grp) {
      if (!q || grp.name.toLowerCase().indexOf(q) !== -1 || String(grp.group_id) === q) {
        list.push({
          icon: grp.closed ? "lock" : "hash",
          label: grp.name,
          sub: "Nhóm #" + grp.group_id + (grp.closed ? " · Đã đóng" : ""),
          run: function () { selectRoom("group:" + grp.group_id); }
        });
      }
    });

    const actions = [
      { icon: "userPlus", label: "Kết bạn mới theo Username", sub: "Thao tác nhanh", run: function () { openModal("friendModal"); } },
      { icon: "plus", label: "Tạo nhóm trò chuyện mới", sub: "Thao tác nhanh", run: function () { openModal("createGroupModal"); } },
      { icon: "settings", label: "Mở Cài đặt giao diện & âm thanh", sub: "Cài đặt", run: function () { openModal("settingsModal"); } },
      {
        icon: effectiveTheme() === "dark" ? "sun" : "moon",
        label: "Chuyển đổi chế độ Sáng / Tối",
        sub: "Giao diện",
        run: function () {
          state.settings.theme = effectiveTheme() === "dark" ? "light" : "dark";
          applySettingsToDom();
          persistSettings();
        }
      }
    ];

    actions.forEach(function (act) {
      if (!q || act.label.toLowerCase().indexOf(q) !== -1) {
        list.push(act);
      }
    });

    state.cmdkItems = list.slice(0, 18);
    state.cmdkIndex = 0;
    paintCmdKSelection();
  }

  function paintCmdKSelection() {
    if (state.cmdkItems.length === 0) {
      dom.cmdkResults.innerHTML =
        '<div style="padding:18px;text-align:center;font-size:var(--text-sm);color:var(--neutral-9);">Không tìm thấy kết quả phù hợp.</div>';
      return;
    }
    dom.cmdkResults.innerHTML = state.cmdkItems.map(function (it, idx) {
      return (
        '<button type="button" class="cmdk-item' + (idx === state.cmdkIndex ? " selected" : "") + '" data-cmdk-idx="' + idx + '">' +
        '<span class="cmdk-item-left">' + Icons.svg(it.icon, "icon-sm") + "<span>" + Fmt.escapeHtml(it.label) + "</span></span>" +
        '<span class="cmdk-item-type">' + Fmt.escapeHtml(it.sub) + "</span></button>"
      );
    }).join("");
  }

  function toggleRoomSearch(forceState) {
    state.roomSearchOpen = typeof forceState === "boolean" ? forceState : !state.roomSearchOpen;
    dom.roomSearchBar.hidden = !state.roomSearchOpen;
    if (!state.roomSearchOpen) {
      state.roomSearchQuery = "";
      dom.roomSearchInput.value = "";
      renderMessages({ scrollToBottomIfStuck: true });
    } else {
      dom.roomSearchInput.focus();
    }
  }

  function cycleConversation(delta) {
    const buttons = Array.from(dom.sidebarList.querySelectorAll("[data-room-key]"));
    if (buttons.length === 0) return;
    const keys = buttons.map(function (b) { return b.getAttribute("data-room-key"); });
    let idx = keys.indexOf(state.activeRoomKey);
    idx = idx === -1 ? 0 : (idx + delta + keys.length) % keys.length;
    selectRoom(keys[idx]);
  }

  /* ========================================================================
     Event Listeners Wiring
     ======================================================================== */
  function bindEvents() {
    if (mediaLight && mediaLight.addEventListener) {
      mediaLight.addEventListener("change", function () {
        if (state.settings.theme === "system") applySettingsToDom();
      });
    }

    dom.tabLogin.onclick = function () { setAuthMode("login"); };
    dom.tabRegister.onclick = function () { setAuthMode("register"); };
    dom.btnAuthSettings.onclick = function () { openModal("settingsModal"); };
    dom.authForm.addEventListener("submit", handleAuthSubmit);

    dom.btnTogglePw.onclick = function () {
      const isPw = dom.passwordInput.type === "password";
      dom.passwordInput.type = isPw ? "text" : "password";
      dom.btnTogglePw.innerHTML = Icons.svg(isPw ? "eyeOff" : "eye", "icon-sm");
    };

    dom.btnReconnectAuth.onclick = function () {
      const ep = validateEndpointInputs();
      if (ep) Bridge.connect(ep.host, ep.port);
    };

    dom.btnNetBannerReconnect.onclick = function () {
      const st = Bridge.getState();
      if (st.state === "connected" && state.me && !state.socketAuthed) {
        const uname = state.me.username;
        scheduleSaveLocalHistory();
        resetToAuthScreen("Đường truyền đã khôi phục. Vui lòng nhập lại mật khẩu cho @" + uname + " để gửi tiếp tin đang chờ.");
        dom.usernameInput.value = uname;
        dom.passwordInput.focus();
      } else {
        Bridge.connect(st.host, st.port);
      }
    };

    dom.btnRefreshAll.onclick = function () {
      syncAllServerLists();
      showToast("info", "Đang đồng bộ", "Đã làm mới danh sách bạn bè, nhóm và lời mời.");
    };

    dom.btnOpenCmdK.onclick = function () { openModal("cmdkModal"); };
    dom.btnOpenAddFriend.onclick = function () { openModal("friendModal"); };
    dom.btnOpenCreateGroup.onclick = function () { openModal("createGroupModal"); };
    dom.btnOpenSettings.onclick = function () { openModal("settingsModal"); };
    dom.btnLogout.onclick = handleLogout;

    dom.btnToggleSound.onclick = function () {
      state.settings.soundEnabled = !state.settings.soundEnabled;
      applySettingsToDom();
      persistSettings();
      if (state.settings.soundEnabled) Sound.playSent(true);
    };

    dom.btnMobileSidebar.onclick = function () {
      dom.leftSidebar.classList.toggle("mobile-open");
      dom.drawerBackdrop.classList.toggle("visible");
    };
    dom.drawerBackdrop.onclick = function () {
      dom.leftSidebar.classList.remove("mobile-open");
      dom.drawerBackdrop.classList.remove("visible");
    };

    document.querySelectorAll(".sidebar-tab").forEach(function (tab) {
      tab.addEventListener("click", function () {
        state.sidebarFilter = tab.getAttribute("data-filter");
        renderSidebar();
      });
    });

    dom.sidebarList.addEventListener("click", async function (e) {
      const roomBtn = e.target.closest("[data-room-key]");
      if (roomBtn) {
        selectRoom(roomBtn.getAttribute("data-room-key"));
        return;
      }
      const accFreq = e.target.closest("[data-accept-freq]");
      if (accFreq) {
        const id = accFreq.getAttribute("data-accept-freq");
        try {
          const res = await Bridge.request("friend.request.accept", { friend_request_id: id });
          state.incomingFriendReqs = state.incomingFriendReqs.filter(function (x) { return String(x.friend_request_id) !== String(id); });
          if (res.friend) {
            state.friends.set(String(res.friend.user_id), res.friend);
            ensureRoom("direct", res.friend.user_id);
          }
          showToast("success", "Đã chấp nhận kết bạn", "Giờ bạn có thể trò chuyện trực tiếp.");
          state.sidebarFilter = "all";
          renderSidebar();
          updateWindowBadgeTitle();
          if (res.friend) selectRoom("dm:" + res.friend.user_id);
        } catch (err) {
          showToast("error", "Không thể chấp nhận", Fmt.friendlyError(err));
        }
        return;
      }
      const rejFreq = e.target.closest("[data-reject-freq]");
      if (rejFreq) {
        const id = rejFreq.getAttribute("data-reject-freq");
        try {
          await Bridge.request("friend.request.reject", { friend_request_id: id });
          state.incomingFriendReqs = state.incomingFriendReqs.filter(function (x) { return String(x.friend_request_id) !== String(id); });
          renderSidebar();
          updateWindowBadgeTitle();
        } catch (err) {
          showToast("error", "Lỗi từ chối lời mời", Fmt.friendlyError(err));
        }
        return;
      }
      const accGinv = e.target.closest("[data-accept-ginv]");
      if (accGinv) {
        const id = accGinv.getAttribute("data-accept-ginv");
        try {
          const res = await Bridge.request("group.invite.accept", { invitation_id: id });
          state.groupInvites = state.groupInvites.filter(function (x) { return String(x.invitation_id) !== String(id); });
          if (res.group) {
            const g = res.group;
            state.groups.set(String(g.group_id), {
              group_id: String(g.group_id),
              name: g.name,
              visibility: g.visibility,
              owner_user_id: String(g.owner_user_id),
              member_count: Number(g.member_count || 1),
              closed: false
            });
            ensureRoom("group", g.group_id);
            state.sidebarFilter = "all";
            renderSidebar();
            updateWindowBadgeTitle();
            selectRoom("group:" + g.group_id);
          }
          showToast("success", "Đã tham gia nhóm", res.group ? res.group.name : "");
        } catch (err) {
          showToast("error", "Không thể tham gia nhóm", Fmt.friendlyError(err));
        }
        return;
      }
      const rejGinv = e.target.closest("[data-reject-ginv]");
      if (rejGinv) {
        const id = rejGinv.getAttribute("data-reject-ginv");
        try {
          await Bridge.request("group.invite.reject", { invitation_id: id });
          state.groupInvites = state.groupInvites.filter(function (x) { return String(x.invitation_id) !== String(id); });
          renderSidebar();
          updateWindowBadgeTitle();
        } catch (err) {
          showToast("error", "Không thể từ chối", Fmt.friendlyError(err));
        }
      }
    });

    /* Header & Search controls */
    dom.btnRoomSearch.onclick = function () { toggleRoomSearch(); };
    dom.btnCloseRoomSearch.onclick = function () { toggleRoomSearch(false); };
    dom.roomSearchInput.addEventListener("input", function () {
      state.roomSearchQuery = dom.roomSearchInput.value;
      renderMessages({ preserveScroll: false });
    });

    dom.btnRoomInvite.onclick = function () {
      if (state.activeRoomKey && state.activeRoomKey.indexOf("group:") === 0) {
        openGroupInviteModal(state.activeRoomKey.split(":")[1]);
      }
    };

    dom.btnToggleInspector.onclick = function () {
      state.inspectorOpen = !state.inspectorOpen;
      dom.btnToggleInspector.classList.toggle("active", state.inspectorOpen);
      dom.inspectorPanel.classList.toggle("collapsed", !state.inspectorOpen);
      if (state.inspectorOpen) renderInspector();
    };
    dom.btnCloseInspector.onclick = function () {
      state.inspectorOpen = false;
      dom.btnToggleInspector.classList.remove("active");
      dom.inspectorPanel.classList.add("collapsed");
    };

    /* Virtualized Scroll & Scroll-to-bottom button */
    dom.messageViewport.addEventListener("scroll", function () {
      const vp = dom.messageViewport;
      const distFromBottom = vp.scrollHeight - vp.scrollTop - vp.clientHeight;
      state.stickToBottom = distFromBottom < 56;

      if (state.stickToBottom && state.activeRoomKey) {
        const room = state.rooms.get(state.activeRoomKey);
        if (room) room.unreadCount = 0;
        dom.btnScrollBottom.hidden = true;
        dom.scrollBottomBadge.hidden = true;
        updateWindowBadgeTitle();
      } else {
        dom.btnScrollBottom.hidden = distFromBottom < 180;
      }

      if (state.activeRoomKey && !state.roomSearchOpen) {
        const room = state.rooms.get(state.activeRoomKey);
        if (room && room.messages.length > VIRTUAL_THRESHOLD) {
          const approxIdx = Math.max(0, Math.floor(vp.scrollTop / VIRTUAL_EST_ROW_PX) - 18);
          if (Math.abs(approxIdx - state.virtualStart) >= 20) {
            state.virtualStart = approxIdx;
            renderMessages({ preserveScroll: false });
          }
        }
      }
    });

    dom.btnScrollBottom.onclick = function () {
      state.stickToBottom = true;
      if (state.activeRoomKey) {
        const room = state.rooms.get(state.activeRoomKey);
        if (room) room.unreadCount = 0;
      }
      renderMessages({ scrollToBottomIfStuck: true });
      dom.btnScrollBottom.hidden = true;
      dom.scrollBottomBadge.hidden = true;
      updateWindowBadgeTitle();
    };

    /* Message interactions: copy code, reply, retry, context menu */
    dom.messageListInner.addEventListener("click", function (e) {
      const copyCodeBtn = e.target.closest("[data-copy-code]");
      if (copyCodeBtn) {
        const raw = decodeURIComponent(copyCodeBtn.getAttribute("data-copy-code") || "");
        if (navigator.clipboard && navigator.clipboard.writeText) {
          navigator.clipboard.writeText(raw).catch(function () {});
        }
        showToast("success", "Đã sao chép đoạn mã", "Đoạn mã đã sẵn sàng trong Clipboard.");
        return;
      }

      const retryBtn = e.target.closest("[data-retry-cid]");
      if (retryBtn && state.activeRoomKey) {
        const cid = retryBtn.getAttribute("data-retry-cid");
        const room = state.rooms.get(state.activeRoomKey);
        const msg = room && room.messages.find(function (m) { return m.client_msg_id === cid; });
        if (msg) dispatchOutgoingMessage(room, msg);
        return;
      }

      const replyBtn = e.target.closest("[data-reply-ref]");
      if (replyBtn && state.activeRoomKey) {
        const ref = replyBtn.getAttribute("data-reply-ref");
        const room = state.rooms.get(state.activeRoomKey);
        const msg = room && room.messages.find(function (m) { return String(m.message_id || m.client_msg_id) === String(ref); });
        if (msg) setStagingReply(msg);
        return;
      }

      const copyBtn = e.target.closest("[data-copy-ref]");
      if (copyBtn && state.activeRoomKey) {
        const ref = copyBtn.getAttribute("data-copy-ref");
        const room = state.rooms.get(state.activeRoomKey);
        const msg = room && room.messages.find(function (m) { return String(m.message_id || m.client_msg_id) === String(ref); });
        if (msg && navigator.clipboard) {
          navigator.clipboard.writeText(Fmt.decodeWireText(msg.text).text || "").catch(function () {});
          showToast("success", "Đã sao chép tin nhắn");
        }
        return;
      }

      const jumpEl = e.target.closest("[data-jump-msg]");
      if (jumpEl) {
        const id = jumpEl.getAttribute("data-jump-msg");
        const target = $("msg-" + id) || $("cmsg-" + id);
        if (target) {
          target.scrollIntoView({ behavior: "smooth", block: "center" });
          target.classList.add("highlight-jump");
          setTimeout(function () { target.classList.remove("highlight-jump"); }, 1400);
        }
      }
    });

    dom.messageListInner.addEventListener("contextmenu", function (e) {
      const row = e.target.closest("[data-msg-ref]");
      if (!row || !state.activeRoomKey) return;
      e.preventDefault();
      const ref = row.getAttribute("data-msg-ref");
      const room = state.rooms.get(state.activeRoomKey);
      const msg = room && room.messages.find(function (m) { return String(m.message_id || m.client_msg_id) === String(ref); });
      if (!msg) return;

      const items = [
        {
          icon: "reply",
          label: "Trả lời tin nhắn này",
          action: function () { setStagingReply(msg); }
        },
        {
          icon: "copy",
          label: "Sao chép văn bản",
          action: function () {
            if (navigator.clipboard) {
              navigator.clipboard.writeText(Fmt.decodeWireText(msg.text).text || "").catch(function () {});
            }
            showToast("success", "Đã sao chép nội dung");
          }
        }
      ];

      if (msg.status === "failed") {
        items.push({
          icon: "refresh",
          label: "Gửi lại ngay (chống trùng ID)",
          action: function () { dispatchOutgoingMessage(room, msg); }
        });
      }

      items.push({ sep: true });
      items.push({
        icon: "trash",
        danger: true,
        label: "Ẩn tin nhắn trên thiết bị này",
        action: function () {
          msg.hiddenLocal = true;
          renderMessages({ preserveScroll: true });
        }
      });

      openContextMenu(e.clientX, e.clientY, items);
    });

    /* Composer interactions */
    dom.composerTextarea.addEventListener("input", function () {
      autoResizeTextarea();
      updateComposerByteCounter();
    });

    dom.composerTextarea.addEventListener("keydown", function (e) {
      if (e.key === "Enter" && !e.shiftKey) {
        e.preventDefault();
        sendCurrentMessage();
      }
    });

    dom.btnSendMsg.onclick = sendCurrentMessage;
    dom.btnCancelReply.onclick = function () { setStagingReply(null); };
    dom.btnCancelAttach.onclick = function () { setStagingAttachment(null); };

    dom.btnAttachFile.onclick = function () {
      dom.fileInput.click();
    };
    dom.fileInput.addEventListener("change", async function () {
      const file = dom.fileInput.files && dom.fileInput.files[0];
      if (!file) return;
      try {
        const prepared = await Fmt.prepareAttachmentFile(file);
        setStagingAttachment(prepared);
      } catch (err) {
        showToast("error", "Không thể đính kèm tệp", err.message || String(err));
        dom.fileInput.value = "";
      }
    });

    dom.btnEmojiPicker.onclick = function (e) {
      e.stopPropagation();
      dom.emojiPopover.hidden = !dom.emojiPopover.hidden;
    };
    dom.emojiGrid.addEventListener("click", function (e) {
      const cell = e.target.closest("[data-emoji]");
      if (!cell) return;
      const em = cell.getAttribute("data-emoji");
      const ta = dom.composerTextarea;
      const start = ta.selectionStart || ta.value.length;
      const end = ta.selectionEnd || ta.value.length;
      ta.value = ta.value.slice(0, start) + em + ta.value.slice(end);
      ta.focus();
      ta.selectionStart = ta.selectionEnd = start + em.length;
      dom.emojiPopover.hidden = true;
      autoResizeTextarea();
      updateComposerByteCounter();
    });

    /* Modals & Forms */
    document.querySelectorAll("[data-close-modal]").forEach(function (btn) {
      btn.addEventListener("click", function () {
        closeModal(btn.getAttribute("data-close-modal"));
      });
    });
    document.querySelectorAll(".modal-scrim").forEach(function (scrim) {
      scrim.addEventListener("click", function (e) {
        if (e.target === scrim) scrim.hidden = true;
      });
    });

    dom.addFriendForm.addEventListener("submit", async function (e) {
      e.preventDefault();
      dom.addFriendError.textContent = "";
      const uCheck = Fmt.validateUsername(dom.addFriendInput.value);
      if (!uCheck.ok) {
        dom.addFriendError.textContent = uCheck.error;
        return;
      }
      try {
        const res = await Bridge.request("friend.request.send", { username: uCheck.value });
        dom.addFriendInput.value = "";
        if (res.request) state.outgoingFriendReqs.push(res.request);
        renderOutgoingFriendRequests();
        showToast("success", "Đã gửi lời mời kết bạn", "Đang chờ @" + uCheck.value + " chấp nhận.");
      } catch (err) {
        dom.addFriendError.textContent = Fmt.friendlyError(err);
      }
    });

    dom.createGroupForm.addEventListener("submit", async function (e) {
      e.preventDefault();
      dom.groupNameError.textContent = "";
      const gCheck = Fmt.validateGroupName(dom.groupNameInput.value);
      if (!gCheck.ok) {
        dom.groupNameError.textContent = gCheck.error;
        return;
      }
      try {
        const vis = dom.groupVisSelect.value === "public" ? "public" : "private";
        const res = await Bridge.request("group.create", { name: gCheck.value, visibility: vis });
        dom.groupNameInput.value = "";
        closeModal("createGroupModal");
        if (res.group) {
          const g = res.group;
          state.groups.set(String(g.group_id), {
            group_id: String(g.group_id),
            name: g.name,
            visibility: g.visibility,
            owner_user_id: String(g.owner_user_id),
            member_count: Number(g.member_count || 1),
            closed: false
          });
          ensureRoom("group", g.group_id);
          if (state.sidebarFilter === "friends" || state.sidebarFilter === "invites") {
            state.sidebarFilter = "all";
          }
          renderSidebar();
          selectRoom("group:" + g.group_id);
          showToast("success", "Đã tạo nhóm mới", g.name);
        }
      } catch (err) {
        dom.groupNameError.textContent = Fmt.friendlyError(err);
      }
    });

    dom.quickInviteFriends.addEventListener("click", function (e) {
      const chip = e.target.closest("[data-pick-invitee]");
      if (chip) dom.inviteUsernameInput.value = chip.getAttribute("data-pick-invitee");
    });

    dom.groupInviteForm.addEventListener("submit", async function (e) {
      e.preventDefault();
      dom.groupInviteError.textContent = "";
      const gid = dom.inviteGroupIdInput.value.trim();
      const uCheck = Fmt.validateUsername(dom.inviteUsernameInput.value);
      if (!/^[1-9][0-9]*$/.test(gid)) {
        dom.groupInviteError.textContent = "Mã nhóm phải là số nguyên dương (ví dụ: 1).";
        return;
      }
      if (!uCheck.ok) {
        dom.groupInviteError.textContent = uCheck.error;
        return;
      }
      try {
        await Bridge.request("group.invite.send", { group_id: gid, username: uCheck.value });
        dom.inviteUsernameInput.value = "";
        closeModal("groupInviteModal");
        showToast("success", "Đã gửi lời mời nhóm", "Đã mời @" + uCheck.value + " vào nhóm #" + gid + ".");
      } catch (err) {
        dom.groupInviteError.textContent = Fmt.friendlyError(err);
      }
    });

    /* Command Palette */
    dom.cmdkInput.addEventListener("input", function () {
      renderCmdKResults(dom.cmdkInput.value);
    });
    dom.cmdkInput.addEventListener("keydown", function (e) {
      if (e.key === "ArrowDown") {
        e.preventDefault();
        if (state.cmdkItems.length) {
          state.cmdkIndex = (state.cmdkIndex + 1) % state.cmdkItems.length;
          paintCmdKSelection();
        }
      } else if (e.key === "ArrowUp") {
        e.preventDefault();
        if (state.cmdkItems.length) {
          state.cmdkIndex = (state.cmdkIndex - 1 + state.cmdkItems.length) % state.cmdkItems.length;
          paintCmdKSelection();
        }
      } else if (e.key === "Enter") {
        e.preventDefault();
        const chosen = state.cmdkItems[state.cmdkIndex];
        if (chosen) {
          closeModal("cmdkModal");
          chosen.run();
        }
      }
    });
    dom.cmdkResults.addEventListener("click", function (e) {
      const btn = e.target.closest("[data-cmdk-idx]");
      if (!btn) return;
      const chosen = state.cmdkItems[Number(btn.getAttribute("data-cmdk-idx"))];
      if (chosen) {
        closeModal("cmdkModal");
        chosen.run();
      }
    });

    /* Settings Controls */
    dom.themeSelector.addEventListener("click", function (e) {
      const btn = e.target.closest("[data-theme-choice]");
      if (!btn) return;
      state.settings.theme = btn.getAttribute("data-theme-choice");
      applySettingsToDom();
      persistSettings();
    });
    dom.accentSelector.addEventListener("click", function (e) {
      const btn = e.target.closest("[data-accent-choice]");
      if (!btn) return;
      state.settings.accent = btn.getAttribute("data-accent-choice");
      applySettingsToDom();
      persistSettings();
    });
    dom.fontScaleSelector.addEventListener("click", function (e) {
      const btn = e.target.closest("[data-scale-choice]");
      if (!btn) return;
      state.settings.fontScale = Number(btn.getAttribute("data-scale-choice"));
      applySettingsToDom();
      persistSettings();
    });
    dom.toggleSoundSetting.onclick = function () {
      state.settings.soundEnabled = !state.settings.soundEnabled;
      applySettingsToDom();
      persistSettings();
      if (state.settings.soundEnabled) Sound.playIncoming(true);
    };
    dom.toggleNotifySetting.onclick = function () {
      state.settings.notifyEnabled = !state.settings.notifyEnabled;
      applySettingsToDom();
      persistSettings();
    };
    dom.toggleMotionSetting.onclick = function () {
      state.settings.reducedMotion = !state.settings.reducedMotion;
      applySettingsToDom();
      persistSettings();
    };

    /* Global clicks, tooltips & keyboard shortcuts */
    document.addEventListener("click", function (e) {
      if (!dom.contextMenu.hidden && !e.target.closest("#contextMenu")) {
        closeContextMenu();
      }
      if (!dom.emojiPopover.hidden && !e.target.closest("#emojiPopover") && !e.target.closest("#btnEmojiPicker")) {
        dom.emojiPopover.hidden = true;
      }
    });

    document.addEventListener("mouseover", function (e) {
      const tipTarget = e.target.closest("[data-tooltip]");
      if (!tipTarget) {
        dom.floatingTooltip.hidden = true;
        return;
      }
      const txt = tipTarget.getAttribute("data-tooltip");
      if (!txt) return;
      dom.floatingTooltip.textContent = txt;
      dom.floatingTooltip.hidden = false;
      const r = tipTarget.getBoundingClientRect();
      const tr = dom.floatingTooltip.getBoundingClientRect();
      let left = r.left + r.width / 2 - tr.width / 2;
      left = Math.max(8, Math.min(left, window.innerWidth - tr.width - 8));
      let top = r.top - tr.height - 7;
      if (top < 8) top = r.bottom + 7;
      dom.floatingTooltip.style.left = left + "px";
      dom.floatingTooltip.style.top = top + "px";
    });

    document.addEventListener("keydown", function (e) {
      if ((e.ctrlKey || e.metaKey) && e.key.toLowerCase() === "k") {
        if (state.me) {
          e.preventDefault();
          openModal("cmdkModal");
        }
      } else if ((e.ctrlKey || e.metaKey) && e.key.toLowerCase() === "f") {
        if (state.me && state.activeRoomKey) {
          e.preventDefault();
          toggleRoomSearch(true);
        }
      } else if ((e.ctrlKey || e.metaKey) && e.key === "ArrowUp") {
        if (state.me) {
          e.preventDefault();
          cycleConversation(-1);
        }
      } else if ((e.ctrlKey || e.metaKey) && e.key === "ArrowDown") {
        if (state.me) {
          e.preventDefault();
          cycleConversation(1);
        }
      } else if (e.key === "Escape") {
        closeAllOverlays();
        if (state.roomSearchOpen) toggleRoomSearch(false);
      }
    });
  }

  /* ========================================================================
     Bridge Wiring & Boot
     ======================================================================== */
  function init() {
    cacheDom();
    state.inspectorOpen = window.innerWidth >= 880;
    injectStaticIcons();
    bindEvents();
    applySettingsToDom();

    Bridge.on("boot", function (boot) {
      if (boot.settings && typeof boot.settings === "object") {
        Object.assign(state.settings, boot.settings);
      }
      const host = boot.default_host || state.settings.lastHost || "127.0.0.1";
      const port = Number(boot.default_port || state.settings.lastPort || 5555);
      dom.hostInput.value = host;
      dom.portInput.value = String(port);
      if (state.settings.lastUsername) {
        dom.usernameInput.value = state.settings.lastUsername;
      }
      applySettingsToDom();
      Bridge.connect(host, port);
    });

    Bridge.on("state", function (st) {
      if (st.state !== "connected") {
        state.socketAuthed = false;
      }
      renderConnectionIndicators();
      if (st.state === "connected" && state.me && state.socketAuthed) {
        flushQueuedMessagesOnReconnect();
      }
    });

    Bridge.on("rtt", function () {
      renderConnectionIndicators();
    });

    Bridge.on("event", handleServerPushEvent);

    Bridge.uiReady();
  }

  /* Xuất API hỗ trợ kiểm thử tự động & tùy chỉnh nhanh */
  window.PulseApp = {
    state: state,
    openModal: openModal,
    closeAllOverlays: closeAllOverlays,
    selectRoom: selectRoom,
    setTheme: function (theme, accent) {
      if (theme) state.settings.theme = theme;
      if (accent) state.settings.accent = accent;
      applySettingsToDom();
    },
    autoLoginForTest: async function (username, password) {
      dom.usernameInput.value = username;
      dom.passwordInput.value = password;
      setAuthMode("login");
      await handleAuthSubmit(new Event("submit"));
    }
  };

  if (document.readyState === "loading") {
    document.addEventListener("DOMContentLoaded", init);
  } else {
    init();
  }
})();
