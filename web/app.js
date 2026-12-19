/**
 * TCP Chat Application — Web GUI Frontend Client
 * Kết nối thời gian thực qua WebSocket Gateway tới C11 TCP Server
 */

// Trạng thái ứng dụng toàn cục
const State = {
  ws: null,
  connected: false,
  nextRequestId: 1,
  pendingRequests: new Map(), // reqId -> { resolve, reject }
  currentUser: null, // { user_id, username }
  activeChat: null, // { type: 'direct'|'group', id: number, name: string, online: boolean }
  friends: [], // mảng bạn bè
  groups: [], // mảng nhóm
  requests: [], // mảng lời mời
  messages: new Map(), // key: 'direct:ID' hoặc 'group:ID' -> array of message objects
};

// ============================================================================
// 1. WEBSOCKET & WIRE PROTOCOL ENGINE
// ============================================================================

function initWebSocket() {
  let host = window.location.host;
  if (!host || host === '') {
    host = 'localhost:8080';
  }
  const protocol = window.location.protocol === 'https:' ? 'wss:' : 'ws:';
  const wsUrl = `${protocol}//${host}/ws`;

  updateConnectionBanner(true, 'Đang kết nối tới máy chủ...');
  try {
    State.ws = new WebSocket(wsUrl);
  } catch (err) {
    console.error('Không thể tạo WebSocket:', err);
    State.connected = false;
    updateConnectionBanner(true, 'Không thể kết nối! Vui lòng truy cập qua http://localhost:8080');
    return;
  }

  State.ws.onopen = () => {
    State.connected = true;
    updateConnectionBanner(false);
  };

  State.ws.onclose = () => {
    State.connected = false;
    updateConnectionBanner(true, 'Mất kết nối tới Gateway! Đang thử lại sau 2 giây...');
    setTimeout(initWebSocket, 2000);
  };

  State.ws.onerror = () => {
    State.connected = false;
  };

  State.ws.onmessage = (event) => {
    try {
      const msg = JSON.parse(event.data);
      handleIncomingWireMessage(msg);
    } catch (e) {
      console.error('Lỗi parse JSON từ server:', e, event.data);
    }
  };
}

function updateConnectionBanner(show, text = '') {
  const banner = document.getElementById('connection-banner');
  if (!banner) return;
  if (show) {
    banner.classList.remove('hidden');
    banner.querySelector('span').textContent = text;
  } else {
    banner.classList.add('hidden');
  }
}

function sendRequest(type, data = {}) {
  return new Promise((resolve, reject) => {
    function doSend() {
      if (!State.ws || State.ws.readyState !== WebSocket.OPEN) {
        return reject(new Error('Chưa kết nối tới máy chủ. Vui lòng kiểm tra backend và tải lại trang.'));
      }

      const reqId = String(State.nextRequestId++);
      const envelope = {
        v: 1,
        kind: 'request',
        type: type,
        request_id: reqId,
        data: data,
      };

      State.pendingRequests.set(reqId, { resolve, reject });
      State.ws.send(JSON.stringify(envelope));
    }

    if (State.ws && State.ws.readyState === WebSocket.CONNECTING) {
      State.ws.addEventListener('open', doSend, { once: true });
      setTimeout(() => {
        if (!State.connected) {
          reject(new Error('Kết nối tới máy chủ quá hạn (timeout).'));
        }
      }, 4000);
    } else {
      doSend();
    }
  });
}

function handleIncomingWireMessage(msg) {
  if (msg.kind === 'response') {
    const handler = State.pendingRequests.get(msg.request_id);
    if (handler) {
      State.pendingRequests.delete(msg.request_id);
      if (msg.ok) {
        handler.resolve(msg.data);
      } else {
        const err = new Error(msg.error ? msg.error.message : 'Yêu cầu thất bại');
        err.code = msg.error ? msg.error.code : 'UNKNOWN_ERROR';
        handler.reject(err);
      }
    }
    return;
  }

  if (msg.kind === 'event') {
    handleServerPushEvent(msg.type, msg.data);
    return;
  }
}

function handleServerPushEvent(type, data) {
  switch (type) {
    case 'connection.ready':
      State.connected = true;
      updateConnectionBanner(false);
      break;

    case 'protocol.error':
      if (data && data.code === 'BACKEND_UNAVAILABLE') {
        updateConnectionBanner(true, data.message || 'Không thể kết nối tới backend C TCP Server.');
      }
      break;

    case 'heartbeat.ping':
      // Tự động phản hồi heartbeat.pong
      if (data && data.nonce && State.ws && State.ws.readyState === WebSocket.OPEN) {
        State.ws.send(JSON.stringify({
          v: 1,
          kind: 'control',
          type: 'heartbeat.pong',
          data: { nonce: data.nonce }
        }));
      }
      break;

    case 'direct.message':
      // Tự động ACK theo đúng Wire Protocol catalog (messages: [{ scope, message_id }])
      if (data && data.message_id) {
        sendRequest('delivery.ack', {
          messages: [{ scope: 'direct', message_id: String(data.message_id) }]
        }).catch((err) => console.warn('Lỗi gửi ACK direct:', err));
      }
      onReceiveDirectMessage(data);
      break;

    case 'group.message':
      // Tự động ACK theo đúng Wire Protocol catalog (messages: [{ scope, message_id }])
      if (data && data.message_id) {
        sendRequest('delivery.ack', {
          messages: [{ scope: 'group', message_id: String(data.message_id) }]
        }).catch((err) => console.warn('Lỗi gửi ACK group:', err));
      }
      onReceiveGroupMessage(data);
      break;

    case 'presence.changed':
      onPresenceChanged(data);
      break;

    case 'friend.request.received':
      loadPendingRequests();
      break;

    case 'friend.request.resolved':
    case 'friend.changed':
      loadFriends();
      loadPendingRequests();
      break;

    case 'group.invite.received':
    case 'group.invite.resolved':
      loadPendingRequests();
      break;

    case 'group.member.changed':
    case 'group.owner.changed':
    case 'group.closed':
      loadGroups();
      break;
  }
}

// Sinh chuỗi hex 32 ký tự ngẫu nhiên cho client_msg_id
function generateClientMsgId() {
  const chars = '0123456789abcdef';
  let res = '';
  for (let i = 0; i < 32; i++) {
    res += chars[Math.floor(Math.random() * 16)];
  }
  return res;
}

// ============================================================================
// 2. AUTHENTICATION (Đăng nhập & Đăng ký)
// ============================================================================

let currentAuthTab = 'login';

function switchAuthTab(tab) {
  currentAuthTab = tab;
  const btnLogin = document.getElementById('tab-btn-login');
  const btnReg = document.getElementById('tab-btn-register');
  const confirmGroup = document.getElementById('confirm-password-group');
  const submitText = document.querySelector('#btn-auth-submit .btn-text');
  const alertBox = document.getElementById('auth-alert');

  alertBox.classList.add('hidden');

  if (tab === 'login') {
    btnLogin.classList.add('active');
    btnReg.classList.remove('active');
    confirmGroup.classList.add('hidden');
    submitText.textContent = 'Đăng nhập';
  } else {
    btnLogin.classList.remove('active');
    btnReg.classList.add('active');
    confirmGroup.classList.remove('hidden');
    submitText.textContent = 'Đăng ký tài khoản';
  }
}

function togglePasswordVisibility(inputId, btn) {
  const input = document.getElementById(inputId);
  if (!input) return;
  if (input.type === 'password') {
    input.type = 'text';
    btn.style.color = '#3b82f6';
  } else {
    input.type = 'password';
    btn.style.color = '';
  }
}

async function handleAuthSubmit(event) {
  event.preventDefault();
  const username = document.getElementById('auth-username').value.trim();
  const password = document.getElementById('auth-password').value;
  const confirmPw = document.getElementById('auth-confirm-password').value;
  const alertBox = document.getElementById('auth-alert');
  const btnSubmit = document.getElementById('btn-auth-submit');
  const btnSpinner = btnSubmit.querySelector('.btn-spinner');
  const btnText = btnSubmit.querySelector('.btn-text');

  alertBox.classList.add('hidden');

  if (currentAuthTab === 'register') {
    if (password !== confirmPw) {
      alertBox.textContent = 'Mật khẩu xác nhận không khớp!';
      alertBox.className = 'auth-alert error';
      alertBox.classList.remove('hidden');
      return;
    }
  }

  // Bật loading spinner
  btnSpinner.classList.remove('hidden');
  btnText.classList.add('hidden');
  btnSubmit.disabled = true;

  try {
    if (currentAuthTab === 'register') {
      await sendRequest('auth.register', { username, password });
      alertBox.textContent = 'Đăng ký thành công! Đang tự động đăng nhập...';
      alertBox.className = 'auth-alert success';
      alertBox.classList.remove('hidden');
    }

    // Đăng nhập
    const loginData = await sendRequest('auth.login', { username, password });
    const userObj = loginData.user || loginData;
    State.currentUser = {
      user_id: userObj.user_id,
      username: userObj.username,
    };

    // Chuyển sang màn hình Chat chính
    enterAppScreen();
  } catch (err) {
    alertBox.textContent = err.message || 'Đã có lỗi xảy ra';
    alertBox.className = 'auth-alert error';
    alertBox.classList.remove('hidden');
  } finally {
    btnSpinner.classList.add('hidden');
    btnText.classList.remove('hidden');
    btnSubmit.disabled = false;
  }
}

function enterAppScreen() {
  document.getElementById('auth-screen').classList.add('hidden');
  document.getElementById('app-screen').classList.remove('hidden');

  // Cập nhật thông tin profile của tôi
  const myAvatar = document.getElementById('my-avatar');
  const myUsername = document.getElementById('my-username');
  const myUserId = document.getElementById('my-user-id');

  myAvatar.textContent = (State.currentUser.username[0] || 'U').toUpperCase();
  myUsername.textContent = State.currentUser.username;
  myUserId.textContent = `#${State.currentUser.user_id}`;

  // Tải dữ liệu ban đầu
  loadFriends();
  loadGroups();
  loadPendingRequests();
}

async function handleLogout() {
  try {
    await sendRequest('auth.logout', {});
  } catch (e) {
    // ignore
  }
  State.currentUser = null;
  State.activeChat = null;
  State.messages.clear();

  document.getElementById('app-screen').classList.add('hidden');
  document.getElementById('auth-screen').classList.remove('hidden');
  document.getElementById('auth-form').reset();
  switchAuthTab('login');
}

// ============================================================================
// 3. SIDEBAR TABS & DATA LOADING (Bạn bè, Nhóm, Lời mời)
// ============================================================================

let currentSidebarTab = 'friends';

function switchSidebarTab(tab) {
  currentSidebarTab = tab;
  const tabF = document.getElementById('tab-friends');
  const tabG = document.getElementById('tab-groups');
  const tabR = document.getElementById('tab-requests');

  const listF = document.getElementById('list-friends');
  const listG = document.getElementById('list-groups');
  const listR = document.getElementById('list-requests');

  tabF.classList.toggle('active', tab === 'friends');
  tabG.classList.toggle('active', tab === 'groups');
  tabR.classList.toggle('active', tab === 'requests');

  listF.classList.toggle('hidden', tab !== 'friends');
  listG.classList.toggle('hidden', tab !== 'groups');
  listR.classList.toggle('hidden', tab !== 'requests');
}

async function loadFriends() {
  try {
    const res = await sendRequest('friend.list', {});
    State.friends = res.friends || [];
    renderFriendsList(State.friends);
  } catch (err) {
    console.error('Không thể tải danh sách bạn bè:', err);
  }
}

function renderFriendsList(friends) {
  const container = document.getElementById('list-friends');
  container.innerHTML = '';

  if (friends.length === 0) {
    container.innerHTML = `
      <div style="text-align: center; padding: 32px 16px; color: var(--text-muted); font-size: 0.875rem;">
        Chưa có bạn bè nào.<br>Bấm <b>Kết bạn</b> phía dưới để kết nối!
      </div>`;
    return;
  }

  friends.forEach((f) => {
    const item = document.createElement('div');
    const isActive = State.activeChat && State.activeChat.type === 'direct' && String(State.activeChat.id) === String(f.user_id);
    item.className = `list-item ${isActive ? 'active' : ''}`;
    item.onclick = () => selectDirectChat(f);

    const initial = (f.username[0] || 'F').toUpperCase();
    const isOnline = f.presence === 'online' || f.online === true;

    item.innerHTML = `
      <div class="item-avatar-wrapper">
        <div class="item-avatar">${initial}</div>
        <span class="status-dot ${isOnline ? 'dot-online' : 'dot-offline'}"></span>
      </div>
      <div class="item-info">
        <div class="item-name-row">
          <span class="item-name">${escapeHtml(f.username)}</span>
          <span class="item-tag">#${f.user_id}</span>
        </div>
        <div class="item-preview">${isOnline ? '🟢 Trực tuyến' : '⚪ Ngoại tuyến'}</div>
      </div>
    `;
    container.appendChild(item);
  });
}

async function loadGroups() {
  try {
    const res = await sendRequest('group.list', {});
    State.groups = res.items || res.groups || [];
    renderGroupsList(State.groups);
    if (State.activeChat && State.activeChat.type === 'group') {
      const updated = State.groups.find(g => String(g.group_id) === String(State.activeChat.id));
      if (updated) {
        State.activeChat.name = updated.name;
        State.activeChat.member_count = updated.member_count;
        renderActiveChatHeader();
      } else {
        closeChatMobile();
      }
    }
  } catch (err) {
    console.error('Không thể tải danh sách nhóm:', err);
  }
}

function renderGroupsList(groups) {
  const container = document.getElementById('list-groups');
  container.innerHTML = '';

  if (groups.length === 0) {
    container.innerHTML = `
      <div style="text-align: center; padding: 32px 16px; color: var(--text-muted); font-size: 0.875rem;">
        Chưa tham gia nhóm nào.<br>Bấm <b>Tạo nhóm</b> để bắt đầu!
      </div>`;
    return;
  }

  groups.forEach((g) => {
    const item = document.createElement('div');
    const isActive = State.activeChat && State.activeChat.type === 'group' && String(State.activeChat.id) === String(g.group_id);
    item.className = `list-item ${isActive ? 'active' : ''}`;
    item.onclick = () => selectGroupChat(g);

    const initial = (g.name[0] || 'G').toUpperCase();

    item.innerHTML = `
      <div class="item-avatar-wrapper">
        <div class="item-avatar group-avatar">${initial}</div>
      </div>
      <div class="item-info">
        <div class="item-name-row">
          <span class="item-name">${escapeHtml(g.name)}</span>
          <span class="item-tag">${g.visibility === 'public' ? 'Public' : 'Private'}</span>
        </div>
        <div class="item-preview">${g.member_count} thành viên</div>
      </div>
    `;
    container.appendChild(item);
  });
}

async function loadPendingRequests() {
  try {
    const resFriends = await sendRequest('friend.request.list', { direction: 'incoming' });
    const resInvites = await sendRequest('group.invite.list', {});

    const friendReqs = (resFriends.items || resFriends.requests || []).map(r => ({ ...r, reqType: 'friend' }));
    const groupInvites = (resInvites.items || resInvites.invitations || []).map(i => ({ ...i, reqType: 'group' }));
    
    State.requests = [...friendReqs, ...groupInvites];
    renderRequestsList(State.requests);

    // Cập nhật badge đỏ
    const badge = document.getElementById('requests-badge');
    if (State.requests.length > 0) {
      badge.textContent = State.requests.length;
      badge.classList.remove('hidden');
    } else {
      badge.classList.add('hidden');
    }
  } catch (err) {
    console.error('Không thể tải lời mời:', err);
  }
}

function renderRequestsList(requests) {
  const container = document.getElementById('list-requests');
  container.innerHTML = '';

  if (requests.length === 0) {
    container.innerHTML = `
      <div style="text-align: center; padding: 32px 16px; color: var(--text-muted); font-size: 0.875rem;">
        Không có lời mời nào đang chờ.
      </div>`;
    return;
  }

  requests.forEach((r) => {
    const item = document.createElement('div');
    item.className = 'list-item';

    if (r.reqType === 'friend') {
      const senderName = r.sender ? (r.sender.username || r.sender) : (r.from_username || 'Người dùng');
      const initial = (senderName[0] || 'U').toUpperCase();
      const reqId = r.friend_request_id || r.request_id;
      item.innerHTML = `
        <div class="item-avatar-wrapper">
          <div class="item-avatar">${initial}</div>
        </div>
        <div class="item-info">
          <div class="item-name-row">
            <span class="item-name">${escapeHtml(senderName)}</span>
          </div>
          <div class="item-preview">Lời mời kết bạn</div>
        </div>
        <div style="display: flex; gap: 4px;">
          <button class="btn btn-primary btn-sm" onclick="acceptFriendRequest('${escapeHtml(reqId)}')" title="Chấp nhận">✓</button>
          <button class="btn btn-secondary btn-sm" onclick="rejectFriendRequest('${escapeHtml(reqId)}')" title="Từ chối">✕</button>
        </div>
      `;
    } else {
      const groupName = r.group_name || (r.group && r.group.name) || 'Nhóm';
      const inviterName = r.inviter ? (r.inviter.username || r.inviter) : (r.inviter_username || 'Admin');
      const initial = (groupName[0] || 'G').toUpperCase();
      const inviteId = r.invitation_id || r.id;
      item.innerHTML = `
        <div class="item-avatar-wrapper">
          <div class="item-avatar group-avatar">${initial}</div>
        </div>
        <div class="item-info">
          <div class="item-name-row">
            <span class="item-name">${escapeHtml(groupName)}</span>
          </div>
          <div class="item-preview">Mời vào nhóm bởi @${escapeHtml(inviterName)}</div>
        </div>
        <div style="display: flex; gap: 4px;">
          <button class="btn btn-primary btn-sm" onclick="acceptGroupInvite('${escapeHtml(inviteId)}')" title="Gia nhập">✓</button>
          <button class="btn btn-secondary btn-sm" onclick="rejectGroupInvite('${escapeHtml(inviteId)}')" title="Từ chối">✕</button>
        </div>
      `;
    }
    container.appendChild(item);
  });
}

async function acceptFriendRequest(reqId) {
  try {
    await sendRequest('friend.request.accept', { friend_request_id: String(reqId) });
    await Promise.all([loadPendingRequests(), loadFriends()]);
  } catch (err) {
    alert(err.message);
  }
}

async function rejectFriendRequest(reqId) {
  try {
    await sendRequest('friend.request.reject', { friend_request_id: String(reqId) });
    await loadPendingRequests();
  } catch (err) {
    alert(err.message);
  }
}

async function acceptGroupInvite(invId) {
  try {
    await sendRequest('group.invite.accept', { invitation_id: String(invId) });
    await Promise.all([loadPendingRequests(), loadGroups()]);
  } catch (err) {
    alert(err.message);
  }
}

async function rejectGroupInvite(invId) {
  try {
    await sendRequest('group.invite.reject', { invitation_id: String(invId) });
    await loadPendingRequests();
  } catch (err) {
    alert(err.message);
  }
}

function handleSearch(keyword) {
  const q = keyword.toLowerCase().trim();
  if (currentSidebarTab === 'friends') {
    const filtered = State.friends.filter(f => f.username.toLowerCase().includes(q) || String(f.user_id).includes(q));
    renderFriendsList(filtered);
  } else if (currentSidebarTab === 'groups') {
    const filtered = State.groups.filter(g => g.name.toLowerCase().includes(q) || String(g.group_id).includes(q));
    renderGroupsList(filtered);
  }
}

// ============================================================================
// 4. CHAT AREA & MESSAGING (Trực tiếp & Nhóm)
// ============================================================================

async function selectDirectChat(friend) {
  State.activeChat = {
    type: 'direct',
    id: friend.user_id,
    name: friend.username,
    online: friend.presence === 'online' || friend.online === true,
  };

  renderFriendsList(State.friends);
  renderActiveChatHeader();
  document.getElementById('app-screen').classList.add('chat-open');

  // Tải lịch sử
  const chatKey = `direct:${friend.user_id}`;
  if (!State.messages.has(chatKey)) {
    State.messages.set(chatKey, []);
    try {
      const res = await sendRequest('direct.history', { peer_user_id: String(friend.user_id), limit: 32 });
      const historyItems = res.items || res.messages || [];
      historyItems.forEach(m => {
        State.messages.get(chatKey).push({
          id: m.message_id,
          sender_id: m.sender_id,
          sender_name: String(m.sender_id) === String(State.currentUser.user_id) ? 'Bạn' : friend.username,
          text: m.text,
          created_at: m.created_at,
          delivered_at: m.delivered_at,
          sent_by_me: String(m.sender_id) === String(State.currentUser.user_id),
        });
      });
    } catch (e) {
      console.error('Không thể tải lịch sử chat:', e);
    }
  }

  renderMessages();
}

async function selectGroupChat(group) {
  const g = group.group || group;
  const gid = String(g.group_id || g.id);
  State.activeChat = {
    type: 'group',
    id: gid,
    name: g.name,
    member_count: g.member_count,
  };

  renderGroupsList(State.groups);
  renderActiveChatHeader();
  document.getElementById('app-screen').classList.add('chat-open');

  const chatKey = `group:${gid}`;
  if (!State.messages.has(chatKey)) {
    State.messages.set(chatKey, []);
  }

  renderMessages();
}

function renderActiveChatHeader() {
  document.getElementById('chat-empty-state').classList.add('hidden');
  document.getElementById('chat-active-view').classList.remove('hidden');

  const chat = State.activeChat;
  const avatar = document.getElementById('active-chat-avatar');
  const title = document.getElementById('active-chat-title');
  const status = document.getElementById('active-chat-status');
  const dot = document.getElementById('active-chat-dot');
  const actions = document.getElementById('chat-header-actions');

  avatar.textContent = (chat.name[0] || 'C').toUpperCase();
  title.textContent = chat.name;

  if (chat.type === 'direct') {
    avatar.className = 'chat-avatar';
    dot.className = `status-dot ${chat.online ? 'dot-online' : 'dot-offline'}`;
    status.textContent = chat.online ? 'Đang hoạt động' : 'Ngoại tuyến';
    actions.innerHTML = `
      <button class="btn btn-secondary btn-sm" onclick="handleRemoveFriend(${chat.id})">Hủy kết bạn</button>
    `;
  } else {
    avatar.className = 'chat-avatar group-avatar';
    dot.className = 'status-dot dot-online';
    status.textContent = `Nhóm • ${chat.member_count} thành viên`;
    actions.innerHTML = `
      <button class="btn btn-secondary btn-sm" onclick="openInviteGroupModal(${chat.id})">Mời bạn</button>
      <button class="btn btn-secondary btn-sm" onclick="openGroupMembersModal(${chat.id})">Thành viên</button>
      <button class="btn btn-secondary btn-sm" onclick="handleLeaveGroup(${chat.id})">Rời nhóm</button>
    `;
  }

  document.getElementById('chat-textarea').focus();
}

function renderMessages() {
  const container = document.getElementById('messages-container');
  container.innerHTML = '';

  if (!State.activeChat) return;
  const chatKey = `${State.activeChat.type}:${State.activeChat.id}`;
  const msgs = State.messages.get(chatKey) || [];

  if (msgs.length === 0) {
    container.innerHTML = `
      <div style="text-align: center; margin-top: 40px; color: var(--text-muted); font-size: 0.875rem;">
        Chưa có tin nhắn nào.<br>Hãy là người bắt đầu cuộc trò chuyện!
      </div>`;
    return;
  }

  let lastDateStr = '';
  const todayStr = new Date().toLocaleDateString('vi-VN', { day: '2-digit', month: '2-digit', year: 'numeric' });

  msgs.forEach((m) => {
    const d = new Date(m.created_at || Date.now());
    const dateStr = d.toLocaleDateString('vi-VN', { day: '2-digit', month: '2-digit', year: 'numeric' });
    if (dateStr !== lastDateStr) {
      lastDateStr = dateStr;
      const divider = document.createElement('div');
      divider.className = 'date-divider';
      const displayDate = dateStr === todayStr ? 'Hôm nay' : dateStr;
      divider.innerHTML = `<span>${displayDate}</span>`;
      container.appendChild(divider);
    }

    const row = document.createElement('div');
    row.className = `msg-row ${m.sent_by_me ? 'sent' : 'recv'}`;

    const timeStr = formatTimestamp(m.created_at);

    row.innerHTML = `
      <div class="msg-bubble">
        ${!m.sent_by_me ? `<div class="msg-sender-name">${escapeHtml(m.sender_name)}</div>` : ''}
        <div class="msg-text">${escapeHtml(m.text)}</div>
        <div class="msg-meta">
          <span>${timeStr}</span>
          ${m.sent_by_me ? `<span>${(m.delivered_at || m.delivered) ? '✓✓' : '✓'}</span>` : ''}
        </div>
      </div>
    `;
    container.appendChild(row);
  });

  scrollToBottom();
}

function scrollToBottom() {
  const container = document.getElementById('messages-container');
  container.scrollTop = container.scrollHeight;
}

function handleTextareaKeydown(event) {
  if (event.key === 'Enter' && !event.shiftKey) {
    event.preventDefault();
    handleSendMessage();
  }
}

function autoGrowTextarea(element) {
  element.style.height = 'auto';
  element.style.height = `${Math.min(element.scrollHeight, 120)}px`;
}

async function handleSendMessage() {
  const textarea = document.getElementById('chat-textarea');
  const text = textarea.value.trim();
  if (!text || !State.activeChat) return;

  const clientMsgId = generateClientMsgId();
  textarea.value = '';
  textarea.style.height = 'auto';

  const chat = State.activeChat;
  const chatKey = `${chat.type}:${chat.id}`;
  if (!State.messages.has(chatKey)) {
    State.messages.set(chatKey, []);
  }

  // Thêm tin nhắn tạm vào giao diện
  const localMsg = {
    id: Date.now(),
    sender_id: State.currentUser.user_id,
    sender_name: 'Bạn',
    text: text,
    created_at: Date.now(),
    sent_by_me: true,
  };
  State.messages.get(chatKey).push(localMsg);
  renderMessages();

  try {
    if (chat.type === 'direct') {
      await sendRequest('direct.send', {
        recipient_user_id: String(chat.id),
        client_msg_id: clientMsgId,
        text: text,
      });
    } else {
      await sendRequest('group.send', {
        group_id: String(chat.id),
        client_msg_id: clientMsgId,
        text: text,
      });
    }
  } catch (err) {
    alert(`Không thể gửi tin nhắn: ${err.message}`);
  }
}

function onReceiveDirectMessage(data) {
  const senderId = data.sender ? (data.sender.user_id || data.sender) : data.sender_user_id;
  const isMe = String(senderId) === String(State.currentUser.user_id);
  const otherUserId = isMe ? data.recipient_user_id : senderId;
  const chatKey = `direct:${otherUserId}`;

  if (!State.messages.has(chatKey)) {
    State.messages.set(chatKey, []);
  }

  const senderUsername = data.sender ? (data.sender.username || data.sender_username) : data.sender_username;
  const senderName = isMe ? 'Bạn' : (senderUsername || `User #${senderId}`);

  State.messages.get(chatKey).push({
    id: data.message_id,
    sender_id: senderId,
    sender_name: senderName,
    text: data.text,
    created_at: data.created_at || Date.now(),
    sent_by_me: isMe,
  });

  if (State.activeChat && State.activeChat.type === 'direct' && String(State.activeChat.id) === String(otherUserId)) {
    renderMessages();
  }
}

function onReceiveGroupMessage(data) {
  const chatKey = `group:${data.group_id}`;

  if (!State.groups.some(g => String(g.group_id) === String(data.group_id))) {
    loadGroups();
  }

  if (!State.messages.has(chatKey)) {
    State.messages.set(chatKey, []);
  }

  const senderId = data.sender ? (data.sender.user_id || data.sender) : data.sender_user_id;
  const isMe = String(senderId) === String(State.currentUser.user_id);
  const senderUsername = data.sender ? (data.sender.username || data.sender_username) : data.sender_username;
  const senderName = isMe ? 'Bạn' : (senderUsername || `User #${senderId}`);

  State.messages.get(chatKey).push({
    id: data.message_id,
    sender_id: senderId,
    sender_name: senderName,
    text: data.text,
    created_at: data.created_at || Date.now(),
    sent_by_me: isMe,
  });

  if (State.activeChat && State.activeChat.type === 'group' && String(State.activeChat.id) === String(data.group_id)) {
    renderMessages();
  }
}

function onPresenceChanged(data) {
  const f = State.friends.find(x => String(x.user_id) === String(data.user_id));
  if (f) {
    const isOnline = (typeof data.online === 'boolean') ? data.online : (data.status === 'online');
    f.online = isOnline;
    f.presence = isOnline ? 'online' : 'offline';
    renderFriendsList(State.friends);

    if (State.activeChat && State.activeChat.type === 'direct' && String(State.activeChat.id) === String(data.user_id)) {
      State.activeChat.online = f.online;
      renderActiveChatHeader();
    }
  }
}

function closeChatMobile() {
  document.getElementById('app-screen').classList.remove('chat-open');
  State.activeChat = null;
  document.getElementById('chat-active-view').classList.add('hidden');
  document.getElementById('chat-empty-state').classList.remove('hidden');
  renderFriendsList(State.friends);
  renderGroupsList(State.groups);
}

function handleRemoveFriend(friendId) {
  showConfirmModal({
    title: 'Hủy kết bạn',
    message: 'Bạn có chắc chắn muốn hủy kết bạn? Lịch sử tin nhắn cũ vẫn sẽ được bảo tồn.',
    confirmText: 'Hủy kết bạn',
    isDestructive: true,
    onConfirm: async () => {
      try {
        await sendRequest('friend.remove', { friend_user_id: String(friendId) });
        closeChatMobile();
        await loadFriends();
        showToast('Đã hủy quan hệ bạn bè thành công.', 'info');
      } catch (err) {
        showToast(err.message || 'Không thể hủy kết bạn', 'error');
      }
    }
  });
}

function handleLeaveGroup(groupId) {
  showConfirmModal({
    title: 'Rời khỏi nhóm',
    message: 'Bạn có chắc chắn muốn rời khỏi nhóm trò chuyện này?',
    confirmText: 'Rời nhóm',
    isDestructive: true,
    onConfirm: async () => {
      try {
        await sendRequest('group.leave', { group_id: String(groupId) });
        closeChatMobile();
        await loadGroups();
        showToast('Đã rời khỏi nhóm thành công.', 'info');
      } catch (err) {
        showToast(err.message || 'Không thể rời nhóm', 'error');
      }
    }
  });
}

// ============================================================================
// 5. MODAL DIALOGS, CONFIRM & TOAST SYSTEM
// ============================================================================

function openModal(id) {
  document.getElementById(id).classList.remove('hidden');
}

function closeModal(id) {
  document.getElementById(id).classList.add('hidden');
}

function closeAllModals() {
  document.querySelectorAll('.modal-overlay').forEach(m => m.classList.add('hidden'));
}

document.addEventListener('keydown', (e) => {
  if (e.key === 'Escape') {
    closeAllModals();
  }
});

let pendingConfirmCallback = null;

function showConfirmModal({ title = 'Xác nhận', message, confirmText = 'Xác nhận', isDestructive = false, onConfirm }) {
  document.getElementById('confirm-modal-title').textContent = title;
  document.getElementById('confirm-modal-message').textContent = message;
  const btnConfirm = document.getElementById('btn-confirm-action');
  btnConfirm.textContent = confirmText;
  if (isDestructive) {
    btnConfirm.style.backgroundColor = 'var(--status-error)';
  } else {
    btnConfirm.style.backgroundColor = '';
  }

  pendingConfirmCallback = onConfirm;
  btnConfirm.onclick = () => {
    closeModal('modal-confirm');
    if (pendingConfirmCallback) {
      pendingConfirmCallback();
      pendingConfirmCallback = null;
    }
  };

  openModal('modal-confirm');
}

function showToast(message, type = 'success', duration = 3000) {
  const container = document.getElementById('toast-container');
  if (!container) return;

  const toast = document.createElement('div');
  toast.className = `toast ${type}`;

  let iconSvg = '';
  if (type === 'success') {
    iconSvg = '<svg width="18" height="18" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2.5"><polyline points="20 6 9 17 4 12"></polyline></svg>';
  } else if (type === 'error') {
    iconSvg = '<svg width="18" height="18" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2.5"><circle cx="12" cy="12" r="10"></circle><line x1="12" y1="8" x2="12" y2="12"></line><line x1="12" y1="16" x2="12.01" y2="16"></line></svg>';
  } else {
    iconSvg = '<svg width="18" height="18" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2.5"><circle cx="12" cy="12" r="10"></circle><line x1="12" y1="16" x2="12" y2="12"></line><line x1="12" y1="8" x2="12.01" y2="8"></line></svg>';
  }

  toast.innerHTML = `
    <div class="toast-icon">${iconSvg}</div>
    <div class="toast-message">${escapeHtml(message)}</div>
  `;

  container.appendChild(toast);

  setTimeout(() => {
    toast.classList.add('toast-hide');
    setTimeout(() => {
      toast.remove();
    }, 200);
  }, duration);
}

function closeModalOnBackdrop(event, id) {
  if (event.target.id === id) {
    closeModal(id);
  }
}

function openAddFriendModal() {
  document.getElementById('input-friend-username').value = '';
  document.getElementById('add-friend-alert').classList.add('hidden');
  openModal('modal-add-friend');
  document.getElementById('input-friend-username').focus();
}

async function submitAddFriend(event) {
  event.preventDefault();
  const username = document.getElementById('input-friend-username').value.trim();
  const alertBox = document.getElementById('add-friend-alert');
  alertBox.classList.add('hidden');

  try {
    await sendRequest('friend.request.send', { username });
    showToast('Đã gửi lời mời kết bạn thành công!', 'success');
    closeModal('modal-add-friend');
  } catch (err) {
    alertBox.textContent = err.message || 'Không thể gửi lời mời';
    alertBox.className = 'modal-alert error';
    alertBox.classList.remove('hidden');
  }
}

function openCreateGroupModal() {
  document.getElementById('input-group-name').value = '';
  document.getElementById('create-group-alert').classList.add('hidden');
  openModal('modal-create-group');
  document.getElementById('input-group-name').focus();
}

async function submitCreateGroup(event) {
  event.preventDefault();
  const name = document.getElementById('input-group-name').value.trim();
  const visibility = document.getElementById('select-group-visibility').value;
  const alertBox = document.getElementById('create-group-alert');
  alertBox.classList.add('hidden');

  try {
    const res = await sendRequest('group.create', { name, visibility });
    closeModal('modal-create-group');
    await loadGroups();
    selectGroupChat(res.group || res);
  } catch (err) {
    alertBox.textContent = err.message || 'Không thể tạo nhóm';
    alertBox.className = 'modal-alert error';
    alertBox.classList.remove('hidden');
  }
}

let activeInviteGroupId = null;

function openInviteGroupModal(groupId) {
  activeInviteGroupId = groupId;
  document.getElementById('input-invite-username').value = '';
  document.getElementById('invite-group-alert').classList.add('hidden');
  openModal('modal-invite-group');
  document.getElementById('input-invite-username').focus();
}

async function submitInviteGroup(event) {
  event.preventDefault();
  const username = document.getElementById('input-invite-username').value.trim();
  const alertBox = document.getElementById('invite-group-alert');
  alertBox.classList.add('hidden');

  try {
    await sendRequest('group.invite.send', { group_id: String(activeInviteGroupId), username });
    showToast('Đã gửi lời mời vào nhóm thành công!', 'success');
    closeModal('modal-invite-group');
  } catch (err) {
    alertBox.textContent = err.message || 'Không thể mời vào nhóm';
    alertBox.className = 'modal-alert error';
    alertBox.classList.remove('hidden');
  }
}

async function openGroupMembersModal(groupId) {
  openModal('modal-group-members');
  const list = document.getElementById('group-members-list');
  list.innerHTML = '<div style="padding: 16px; text-align: center; color: var(--text-muted);">Đang tải thành viên...</div>';

  try {
    const res = await sendRequest('group.members', { group_id: String(groupId) });
    const members = res.items || res.members || [];
    list.innerHTML = '';

    members.forEach(m => {
      const item = document.createElement('div');
      item.className = 'member-item';
      item.innerHTML = `
        <div style="display: flex; align-items: center; gap: 10px;">
          <div class="item-avatar">${(m.username[0] || 'U').toUpperCase()}</div>
          <div>
            <div style="font-weight: 600; font-size: 0.9rem;">${escapeHtml(m.username)}</div>
            <div style="font-size: 0.75rem; color: var(--text-muted);">${m.role === 'owner' ? '👑 Chủ nhóm' : 'Thành viên'}</div>
          </div>
        </div>
        <div style="font-size: 0.8rem; color: var(--text-muted);">#${m.user_id}</div>
      `;
      list.appendChild(item);
    });
  } catch (err) {
    list.innerHTML = `<div style="padding: 16px; color: var(--status-error);">${err.message}</div>`;
  }
}

// ============================================================================
// 6. HELPER UTILITIES
// ============================================================================

function escapeHtml(str) {
  if (!str) return '';
  return String(str)
    .replace(/&/g, '&amp;')
    .replace(/</g, '&lt;')
    .replace(/>/g, '&gt;')
    .replace(/"/g, '&quot;')
    .replace(/'/g, '&#039;');
}

function formatTimestamp(ms) {
  if (!ms) return '';
  const d = new Date(ms);
  const hours = String(d.getHours()).padStart(2, '0');
  const minutes = String(d.getMinutes()).padStart(2, '0');
  return `${hours}:${minutes}`;
}

// Khởi chạy WebSocket ngay khi script load hoặc DOM sẵn sàng
if (document.readyState === 'loading') {
  document.addEventListener('DOMContentLoaded', initWebSocket);
} else {
  initWebSocket();
}
