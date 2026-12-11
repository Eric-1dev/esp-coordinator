'use strict';

/* Local-only front-end: no CDN, no external fonts, no telemetry. */

const $ = (id) => document.getElementById(id);

const STATE_LABELS = {
  online: 'Онлайн',
  connecting: 'Подключение…',
  provisioning: 'Режим настройки',
  unconfigured: 'Не настроено',
  offline: 'Нет связи',
};

const RESET_REASONS = {
  0: 'unknown',
  1: 'power-on',
  2: 'external pin',
  3: 'software',
  4: 'panic',
  5: 'interrupt WDT',
  6: 'task WDT',
  7: 'other WDT',
  8: 'deep sleep',
  9: 'brownout',
  10: 'SDIO',
  11: 'USB',
  12: 'JTAG',
  13: 'eFuse',
  14: 'power glitch',
  15: 'CPU lockup',
};

const state = {
  mode: 'dhcp',
  saving: false,
  pollTimer: null,
  toastTimer: null,
  apSsid: '',
  otaSlotSize: 0,
};

const ota = {
  file: null,
  xhr: null,
  busy: false,
};

/* ── Helpers ─────────────────────────────────────────────── */

function setText(id, text) {
  const el = $(id);
  if (el) el.textContent = text;
}

function fmtNum(n) {
  return Number(n || 0).toLocaleString('ru-RU');
}

function fmtBytes(n) {
  n = Number(n || 0);
  if (n < 1024) return `${n} Б`;
  if (n < 1024 * 1024) return `${(n / 1024).toFixed(1)} КиБ`;
  return `${(n / (1024 * 1024)).toFixed(2)} МиБ`;
}

function fmtUptime(sec) {
  sec = Math.max(0, Math.floor(Number(sec) || 0));
  const d = Math.floor(sec / 86400);
  const h = Math.floor((sec % 86400) / 3600);
  const m = Math.floor((sec % 3600) / 60);
  const s = sec % 60;
  if (d > 0) return `${d} д ${h} ч ${m} мин`;
  if (h > 0) return `${h} ч ${m} мин`;
  if (m > 0) return `${m} мин ${s} с`;
  return `${s} с`;
}

function signalQuality(rssi) {
  if (!rssi) return 0;
  return Math.max(0, Math.min(100, Math.round(2 * (Number(rssi) + 100))));
}

function isIPv4(value) {
  const m = String(value).trim().match(/^(\d{1,3})\.(\d{1,3})\.(\d{1,3})\.(\d{1,3})$/);
  return !!m && m.slice(1).every((part) => Number(part) <= 255);
}

function toast(message, kind = 'info', ms = 3500) {
  const el = $('toast');
  el.textContent = message;
  el.dataset.kind = kind;
  el.hidden = false;
  clearTimeout(state.toastTimer);
  state.toastTimer = setTimeout(() => { el.hidden = true; }, ms);
}

function showOverlay(title, hint) {
  setText('overlay-text', title);
  setText('overlay-hint', hint || '');
  $('overlay').hidden = false;
}

function hideOverlay() {
  $('overlay').hidden = true;
}

/* ── HTTP ────────────────────────────────────────────────── */

async function api(path, options = {}) {
  const res = await fetch(path, Object.assign({ cache: 'no-store' }, options));
  const type = res.headers.get('content-type') || '';
  let data = {};
  if (type.includes('application/json')) {
    try { data = await res.json(); } catch (_) { data = {}; }
  }
  if (!res.ok) {
    throw new Error(data.error || `Ошибка HTTP ${res.status}`);
  }
  return data;
}

function formPost(path, params) {
  return api(path, {
    method: 'POST',
    headers: { 'Content-Type': 'application/x-www-form-urlencoded;charset=UTF-8' },
    body: params.toString(),
  });
}

/* ── Status ──────────────────────────────────────────────── */

async function refreshStatus() {
  if (state.saving) return;

  try {
    const st = await api('/api/status');
    renderStatus(st);
  } catch (_) {
    const pill = $('status-pill');
    pill.dataset.state = 'offline';
    setText('status-text', STATE_LABELS.offline);
  }
}

function renderStatus(st) {
  const pill = $('status-pill');
  pill.dataset.state = st.state || 'offline';
  setText('status-text', STATE_LABELS[st.state] || st.state || '—');
  setText('fw-version', `ESP32 · v${st.fw || '?'} · ${st.dhcp ? 'DHCP' : 'static IP'}`);

  setText('wifi-ssid', st.ssid || '—');
  setText('wifi-ip', st.ip || '—');
  setText('wifi-mask', st.netmask || '—');
  setText('wifi-gw', st.gateway || '—');
  setText('wifi-dns', st.dns || '—');

  const rssi = $('wifi-rssi');
  if (st.rssi) {
    rssi.textContent = `${st.rssi} dBm · ${signalQuality(st.rssi)}%`;
    rssi.className = 'state-ok';
  } else {
    rssi.textContent = '—';
    rssi.className = 'state-muted';
  }

  const tcp = $('tcp-state');
  tcp.textContent = st.tcp ? 'подключён' : 'нет';
  tcp.className = st.tcp ? 'state-ok' : 'state-muted';

  setText('uart-rx', `${fmtNum(st.uart_rx)} Б`);
  setText('uart-dropped', fmtBytes(st.uart_dropped));
  setText('heap', fmtBytes(st.heap));
  setText('uptime', fmtUptime(st.uptime));
  setText('reset-reason', RESET_REASONS[st.reset_reason] || `#${st.reset_reason}`);

  /* Provisioning AP notice */
  state.apSsid = st.ap_ssid || '';
  const apCard = $('ap-card');
  apCard.hidden = !st.ap_active;
  if (st.ap_active) {
    setText('ap-ssid', state.apSsid || '—');
  }

  const netHint = $('net-ap-hint');
  netHint.hidden = !st.ap_active;
  if (st.ap_active) {
    netHint.textContent =
      `Устройство в режиме настройки. Точка доступа «${state.apSsid}», ` +
      'адрес http://192.168.4.1/ — эти же настройки доступны по локальной сети.';
  }

  /* Firmware / OTA info */
  setText('ota-current-version', st.fw ? `v${st.fw}` : '—');
  setText('ota-running-partition', st.partition || '—');
  setText('ota-next-partition', st.next_partition || '—');

  const otaAvail = $('ota-available');
  otaAvail.textContent = st.ota_available ? 'да' : 'нет';
  otaAvail.className = st.ota_available ? 'state-ok' : 'state-warn';

  state.otaSlotSize = Number(st.ota_slot_size) || 0;
  setText('ota-slot-size', state.otaSlotSize ? fmtBytes(state.otaSlotSize) : '—');

  const radioBtn = $('radio-restart-btn');
  if (radioBtn) {
    radioBtn.disabled = !st.radio_reset;
    radioBtn.title = st.radio_reset
      ? 'Сброс ESP32-H2 командой NCP_RESET по UART'
      : 'Сброс радио недоступен';
  }
}

/* ── Config ──────────────────────────────────────────────── */

async function loadConfig() {
  try {
    const cfg = await api('/api/config');

    $('ssid').value = cfg.ssid || '';
    $('password').value = '';
    $('password').placeholder = cfg.password_set ? 'не менять' : 'без пароля';

    $('ip').value = cfg.ip || '';
    $('netmask').value = cfg.netmask || '';
    $('gateway').value = cfg.gateway || '';
    $('dns').value = cfg.dns || '';

    $('open-network').checked = !!(cfg.ssid && !cfg.password_set);
    syncOpenNetwork();

    setMode(cfg.dhcp ? 'dhcp' : 'static');
  } catch (e) {
    toast(e.message, 'error');
  }
}

function setMode(mode) {
  state.mode = mode === 'static' ? 'static' : 'dhcp';

  $('mode-dhcp').classList.toggle('is-active', state.mode === 'dhcp');
  $('mode-static').classList.toggle('is-active', state.mode === 'static');
  $('static-fields').hidden = state.mode !== 'static';
}

function syncOpenNetwork() {
  const open = $('open-network').checked;
  const pass = $('password');
  pass.disabled = open;
  if (open) pass.value = '';
  $('toggle-pass').disabled = open;
}

function applyPassword(params) {
  if ($('open-network').checked) {
    params.set('password', '');
    return;
  }
  const pass = $('password').value;
  if (pass) {
    params.set('password', pass);
  } else {
    params.set('password_keep', '1');
  }
}

async function scanNetworks() {
  const btn = $('scan-btn');
  const label = btn.textContent;
  btn.disabled = true;
  btn.textContent = 'Сканирую…';

  try {
    const data = await api('/api/scan');
    renderScan(data.networks || []);
  } catch (e) {
    toast(e.message, 'error', 5000);
  } finally {
    btn.disabled = false;
    btn.textContent = label;
  }
}

function renderScan(networks) {
  const box = $('scan-list');
  box.textContent = '';

  if (!networks.length) {
    const empty = document.createElement('div');
    empty.className = 'scan-empty';
    empty.textContent = 'Сети 2.4 ГГц не найдены. Попробуйте ещё раз.';
    box.appendChild(empty);
    box.hidden = false;
    return;
  }

  networks.slice(0, 20).forEach((net) => {
    const row = document.createElement('button');
    row.type = 'button';
    row.className = 'scan-item';

    const name = document.createElement('span');
    name.className = 'name';
    name.textContent = net.ssid || '(скрытая сеть)';

    const lock = document.createElement('span');
    lock.className = 'lock';
    lock.textContent = net.auth ? 'защищена' : 'открыта';

    const rssi = document.createElement('span');
    rssi.className = 'rssi';
    rssi.textContent = `${net.rssi} dBm`;

    row.append(name, lock, rssi);
    row.addEventListener('click', () => {
      $('ssid').value = net.ssid || '';
      box.hidden = true;
      toast(`Выбрана сеть «${net.ssid}»`, 'ok', 2200);
    });

    box.appendChild(row);
  });

  box.hidden = false;
}

async function useDhcpLease() {
  const ssid = $('ssid').value.trim();
  if (!ssid) {
    toast('Сначала укажите имя сети', 'error');
    return;
  }

  const btn = $('lease-btn');
  const label = btn.textContent;
  btn.disabled = true;
  btn.textContent = 'Подключаюсь…';

  const params = new URLSearchParams({ ssid });
  applyPassword(params);

  try {
    const lease = await formPost('/api/lease', params);
    if (lease.ip) $('ip').value = lease.ip;
    if (lease.netmask) $('netmask').value = lease.netmask;
    if (lease.gateway) $('gateway').value = lease.gateway;
    if (lease.dns) $('dns').value = lease.dns;
    toast('Настройки получены по DHCP', 'ok', 4000);
  } catch (e) {
    toast(e.message, 'error', 6500);
  } finally {
    btn.disabled = false;
    btn.textContent = label;
  }
}

function validateStaticFields() {
  const ip = $('ip').value.trim();
  const mask = $('netmask').value.trim();
  const gw = $('gateway').value.trim();
  const dns = $('dns').value.trim();

  if (!isIPv4(ip)) return 'Введите корректный IP-адрес';
  if (!isIPv4(mask)) return 'Введите корректную маску подсети';
  if (!isIPv4(gw)) return 'Введите корректный адрес шлюза';
  if (dns && !isIPv4(dns)) return 'Введите корректный DNS-адрес';
  if (ip.split('.')[3] === '0') return 'Последний октет IP не может быть 0';
  return '';
}

async function saveConfig() {
  const ssid = $('ssid').value.trim();
  if (!ssid) {
    toast('Укажите имя сети (SSID)', 'error');
    return;
  }

  const params = new URLSearchParams();
  params.set('ssid', ssid);
  params.set('dhcp', state.mode === 'dhcp' ? '1' : '0');
  applyPassword(params);

  if (state.mode === 'static') {
    const error = validateStaticFields();
    if (error) {
      toast(error, 'error');
      return;
    }
    params.set('ip', $('ip').value.trim());
    params.set('netmask', $('netmask').value.trim());
    params.set('gateway', $('gateway').value.trim());
    params.set('dns', $('dns').value.trim());
  }

  state.saving = true;
  $('save-btn').disabled = true;

  try {
    await formPost('/api/config', params);
    showOverlay(
      'Сохранено. Устройство перезагружается…',
      'Если IP-адрес изменится, откройте веб-интерфейс по новому адресу. ' +
      'При неудачном подключении устройство снова поднимет точку доступа настройки.'
    );
    watchReboot();
  } catch (e) {
    state.saving = false;
    $('save-btn').disabled = false;
    toast(e.message, 'error', 6000);
  }
}

/* ── Maintenance ─────────────────────────────────────────── */

async function restartDevice() {
  if (!window.confirm('Перезагрузить устройство?')) return;

  state.saving = true;
  showOverlay('Перезагрузка…', 'Соединение с Zigbee2MQTT восстановится автоматически.');
  try {
    await formPost('/api/restart', new URLSearchParams());
  } catch (_) { /* the socket may drop while the device reboots */ }
  watchReboot();
}

async function factoryReset() {
  const ok = window.confirm(
    'Сбросить все настройки?\n\n' +
    'Будут удалены SSID, пароль Wi-Fi и параметры IP. Устройство перезагрузится ' +
    'и поднимет открытую точку доступа для настройки.'
  );
  if (!ok) return;

  state.saving = true;
  showOverlay(
    'Сброс к заводским настройкам…',
    'После перезагрузки подключитесь к открытой сети zigbee-bridge-XXXX и откройте http://192.168.4.1/'
  );
  try {
    await formPost('/api/factory-reset', new URLSearchParams());
  } catch (_) { /* expected during reboot */ }
  watchReboot();
}

async function restartRadio() {
  const ok = window.confirm(
    'Перезагрузить радио ESP32-H2?\n\n' +
    'Zigbee-сеть и сопряжённые устройства сохранятся. ' +
    'TCP-сессия Zigbee2MQTT переподключится автоматически.'
  );
  if (!ok) return;

  const btn = $('radio-restart-btn');
  btn.disabled = true;
  try {
    await formPost('/api/radio/restart', new URLSearchParams());
    toast('Радио перезагружается, Zigbee2MQTT переподключится автоматически', 'ok', 5000);
  } catch (e) {
    toast(e.message, 'error', 6000);
  } finally {
    setTimeout(() => { btn.disabled = false; }, 1500);
  }
}

function watchReboot() {
  const started = Date.now();

  const tick = async () => {
    try {
      const st = await api('/api/status');
      if (st && st.ok) {
        window.location.reload();
        return;
      }
    } catch (_) { /* still booting or IP changed */ }

    if (Date.now() - started > 60000) {
      setText('overlay-text', 'Устройство не ответило');
      setText('overlay-hint',
        'Проверьте, что вы в той же сети, что и устройство. ' +
        'Если настройка шла через точку доступа — подключитесь к новой сети ' +
        'и откройте IP устройства, либо вернитесь на http://192.168.4.1/ ' +
        'после повторного подъёма точки доступа.');
      return;
    }
    setTimeout(tick, 1500);
  };

  setTimeout(tick, 3000);
}

/* ── Firmware update (OTA) ───────────────────────────────── */

function selectOtaFile(file) {
  if (!file || ota.busy) return;
  if (!/\.bin$/i.test(file.name)) {
    toast('Выберите файл прошивки с расширением .bin', 'error');
    return;
  }
  if (state.otaSlotSize && file.size > state.otaSlotSize) {
    toast(`Файл ${fmtBytes(file.size)} больше OTA-слота ${fmtBytes(state.otaSlotSize)}`, 'error', 6000);
    return;
  }

  ota.file = file;
  setText('ota-file-name', file.name);
  setText('ota-file-size', fmtBytes(file.size));
  $('ota-file-info').hidden = false;
  $('ota-upload-btn').disabled = false;
  $('ota-progress').hidden = true;
  $('ota-progress-text').hidden = true;
  $('ota-progress-bar').style.width = '0%';
}

function clearOtaFile() {
  if (ota.busy) return;
  ota.file = null;
  $('ota-file').value = '';
  $('ota-file-info').hidden = true;
  $('ota-upload-btn').disabled = true;
  $('ota-progress').hidden = true;
  $('ota-progress-text').hidden = true;
  $('ota-progress-bar').style.width = '0%';
}

function setOtaProgress(pct) {
  const clamped = Math.max(0, Math.min(100, Number(pct) || 0));
  $('ota-progress').hidden = false;
  $('ota-progress-text').hidden = false;
  $('ota-progress-bar').style.width = `${clamped}%`;
  setText('ota-progress-text', clamped >= 100 ? 'Проверка образа…' : `${clamped}%`);
}

function otaFailed(message) {
  ota.busy = false;
  ota.xhr = null;
  state.saving = false;
  $('ota-upload-btn').disabled = !ota.file;
  $('ota-clear-btn').disabled = false;
  $('ota-progress').hidden = true;
  $('ota-progress-text').hidden = true;
  $('ota-progress-bar').style.width = '0%';
  toast(message, 'error', 7000);
}

function uploadFirmware() {
  if (!ota.file || ota.busy) return;

  const file = ota.file;
  const ok = window.confirm(
    `Прошить ${file.name} (${fmtBytes(file.size)})?\n\n` +
    'Не отключайте питание до завершения обновления. ' +
    'Устройство перезагрузится автоматически.'
  );
  if (!ok) return;

  ota.busy = true;
  state.saving = true;              /* pause status polling while uploading */
  $('ota-upload-btn').disabled = true;
  $('ota-clear-btn').disabled = true;
  setOtaProgress(0);

  const xhr = new XMLHttpRequest();
  ota.xhr = xhr;
  xhr.open('POST', '/api/ota');
  xhr.setRequestHeader('Content-Type', 'application/octet-stream');

  xhr.upload.addEventListener('progress', (event) => {
    if (!event.lengthComputable) return;
    setOtaProgress(Math.round((event.loaded / event.total) * 100));
  });

  xhr.addEventListener('load', () => {
    let data = {};
    try { data = JSON.parse(xhr.responseText || '{}'); } catch (_) { data = {}; }

    if (xhr.status >= 200 && xhr.status < 300 && data.ok) {
      setText('ota-progress-text', 'Готово, перезагрузка…');
      showOverlay(
        'Прошивка записана. Устройство перезагружается…',
        'Не отключайте питание. Страница перезагрузится, когда устройство снова выйдет на связь.'
      );
      watchReboot();
      return;
    }

    otaFailed(data.error || `Не удалось обновить прошивку (HTTP ${xhr.status})`);
  });

  xhr.addEventListener('error', () => otaFailed('Соединение прервано во время загрузки'));
  xhr.addEventListener('abort', () => otaFailed('Загрузка отменена'));

  xhr.send(file);
}

/* ── UI wiring ───────────────────────────────────────────── */

function switchTab(name) {
  document.querySelectorAll('.tab').forEach((tab) => {
    const active = tab.dataset.tab === name;
    tab.classList.toggle('is-active', active);
    tab.setAttribute('aria-selected', active ? 'true' : 'false');
  });
  document.querySelectorAll('.panel').forEach((panel) => {
    panel.classList.toggle('is-active', panel.id === `panel-${name}`);
  });

  if (name === 'network') loadConfig();
}

function init() {
  document.querySelectorAll('.tab').forEach((tab) => {
    tab.addEventListener('click', () => switchTab(tab.dataset.tab));
  });

  $('ap-goto').addEventListener('click', () => switchTab('network'));
  $('mode-dhcp').addEventListener('click', () => setMode('dhcp'));
  $('mode-static').addEventListener('click', () => setMode('static'));
  $('scan-btn').addEventListener('click', scanNetworks);
  $('lease-btn').addEventListener('click', useDhcpLease);
  $('save-btn').addEventListener('click', saveConfig);
  $('restart-btn').addEventListener('click', restartDevice);
  $('radio-restart-btn').addEventListener('click', restartRadio);
  $('factory-btn').addEventListener('click', factoryReset);

  $('ota-file').addEventListener('change', (event) => {
    selectOtaFile(event.target.files && event.target.files[0]);
  });
  $('ota-upload-btn').addEventListener('click', uploadFirmware);
  $('ota-clear-btn').addEventListener('click', clearOtaFile);

  const drop = $('ota-drop');
  drop.addEventListener('dragenter', (event) => {
    event.preventDefault();
    if (!ota.busy) drop.classList.add('is-drag');
  });
  drop.addEventListener('dragover', (event) => {
    event.preventDefault();
    if (!ota.busy) drop.classList.add('is-drag');
  });
  ['dragleave', 'dragend'].forEach((name) => {
    drop.addEventListener(name, () => drop.classList.remove('is-drag'));
  });
  drop.addEventListener('drop', (event) => {
    event.preventDefault();
    drop.classList.remove('is-drag');
    if (ota.busy) return;
    const file = event.dataTransfer && event.dataTransfer.files && event.dataTransfer.files[0];
    selectOtaFile(file);
  });

  $('toggle-pass').addEventListener('click', () => {
    const input = $('password');
    const show = input.type === 'password';
    input.type = show ? 'text' : 'password';
    $('toggle-pass').textContent = show ? 'Скрыть' : 'Показать';
  });

  $('open-network').addEventListener('change', syncOpenNetwork);

  document.addEventListener('visibilitychange', () => {
    if (!document.hidden) refreshStatus();
  });

  refreshStatus();
  state.pollTimer = setInterval(refreshStatus, 3000);
}

init();
