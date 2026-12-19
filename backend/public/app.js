/**
 * VisionGuard AI - Live Dashboard Client
 * Real-time SSE integration, dynamic cards, audio chime, and simulator.
 */

let allAlerts = [];
let currentFilter = 'ALL';
let activeModalAlertId = null;

// DOM Elements
const sseDot = document.getElementById('sse-dot');
const sseStatusText = document.getElementById('sse-status-text');
const fcmStatusText = document.getElementById('fcm-status-text');
const statTotal = document.getElementById('stat-total-count');
const statHuman = document.getElementById('stat-human-count');
const statDog = document.getElementById('stat-dog-count');
const statNode = document.getElementById('stat-active-node');
const alertGrid = document.getElementById('alert-feed-grid');
const emptyState = document.getElementById('empty-state');
const soundToggle = document.getElementById('sound-toggle');
const btnSimulate = document.getElementById('btn-simulate-alert');
const btnEmptySimulate = document.getElementById('btn-empty-simulate');
const btnClear = document.getElementById('btn-clear-alerts');

// Modal Elements
const modal = document.getElementById('image-modal');
const modalImg = document.getElementById('modal-img');
const modalBadge = document.getElementById('modal-badge');
const modalTitle = document.getElementById('modal-title');
const modalConfidence = document.getElementById('modal-confidence');
const modalVisionMode = document.getElementById('modal-vision-mode');
const modalDeviceId = document.getElementById('modal-device-id');
const modalTimestamp = document.getElementById('modal-timestamp');
const btnDownloadImg = document.getElementById('btn-download-img');
const btnDeleteAlert = document.getElementById('btn-delete-alert');
const btnModalClose = document.getElementById('btn-modal-close');

// ==============================================================================
// WEB AUDIO SYNTHESIZER (No external audio file dependencies!)
// ==============================================================================
function playSecurityChime() {
  if (!soundToggle.checked) return;
  try {
    const ctx = new (window.AudioContext || window.webkitAudioContext)();
    const osc = ctx.createOscillator();
    const gain = ctx.createGain();

    osc.type = 'sine';
    osc.frequency.setValueAtTime(587.33, ctx.currentTime); // D5
    osc.frequency.exponentialRampToValueAtTime(880, ctx.currentTime + 0.15); // A5

    gain.gain.setValueAtTime(0.2, ctx.currentTime);
    gain.gain.exponentialRampToValueAtTime(0.001, ctx.currentTime + 0.5);

    osc.connect(gain);
    gain.connect(ctx.destination);

    osc.start();
    osc.stop(ctx.currentTime + 0.5);
  } catch (err) {
    // AudioContext blocked before interaction
  }
}

// ==============================================================================
// SERVER-SENT EVENTS (SSE) REAL-TIME PIPELINE
// ==============================================================================
function initSSE() {
  const eventSource = new EventSource('/api/v1/stream');

  eventSource.onopen = () => {
    sseDot.classList.add('connected');
    sseStatusText.textContent = 'Live Connected';
  };

  eventSource.onmessage = (event) => {
    try {
      const data = JSON.parse(event.data);
      if (data.type === 'NEW_ALERT' && data.alert) {
        handleIncomingAlert(data.alert);
      } else if (data.type === 'ALERT_DELETED') {
        allAlerts = allAlerts.filter(a => String(a.id) !== String(data.id));
        renderAlerts();
      } else if (data.type === 'ALERTS_CLEARED') {
        allAlerts = [];
        renderAlerts();
      }
    } catch (err) {
      console.error('SSE Message parsing error:', err);
    }
  };

  eventSource.onerror = () => {
    sseDot.classList.remove('connected');
    sseStatusText.textContent = 'Reconnecting...';
    eventSource.close();
    setTimeout(initSSE, 3000);
  };
}

// ==============================================================================
// FETCH INITIAL ALERTS & SERVER HEALTH
// ==============================================================================
async function fetchHealth() {
  try {
    const res = await fetch('/api/v1/health');
    const data = await res.json();
    if (data.fcmConfigured) {
      fcmStatusText.textContent = 'FCM: Active';
      fcmStatusText.style.color = '#10b981';
    } else {
      fcmStatusText.textContent = 'FCM: Simulation';
      fcmStatusText.style.color = '#f59e0b';
    }
  } catch (err) {
    fcmStatusText.textContent = 'FCM: Offline';
  }
}

async function fetchAlertHistory() {
  try {
    const res = await fetch('/api/v1/alerts?limit=50');
    const data = await res.json();
    if (data.success && Array.isArray(data.alerts)) {
      allAlerts = data.alerts;
      renderAlerts();
    }
  } catch (err) {
    console.error('Failed to load alert history:', err);
  }
}

function handleIncomingAlert(alert) {
  // Check if already in list
  if (allAlerts.some(a => a.id === alert.id)) return;

  allAlerts.unshift(alert);
  playSecurityChime();
  renderAlerts();
}

// ==============================================================================
// RENDERING & UI UPDATES
// ==============================================================================
function renderAlerts() {
  updateTelemetry();

  let filtered = allAlerts;
  if (currentFilter !== 'ALL') {
    filtered = allAlerts.filter(a => a.label === currentFilter);
  }

  if (filtered.length === 0) {
    alertGrid.innerHTML = '';
    emptyState.classList.remove('hidden');
    return;
  }

  emptyState.classList.add('hidden');
  alertGrid.innerHTML = filtered.map(alert => createAlertCardHTML(alert)).join('');

  // Attach card click handlers
  document.querySelectorAll('.alert-card').forEach(card => {
    card.addEventListener('click', () => {
      const id = card.dataset.id;
      const found = allAlerts.find(a => String(a.id) === String(id));
      if (found) openModal(found);
    });
  });
}

function updateTelemetry() {
  statTotal.textContent = allAlerts.length;
  statHuman.textContent = allAlerts.filter(a => a.label === 'HUMAN').length;
  statDog.textContent = allAlerts.filter(a => a.label === 'DOG').length;
  if (allAlerts.length > 0 && allAlerts[0].device_id) {
    statNode.textContent = allAlerts[0].device_id;
  }
}

function resolveSnapshotForDisplay(url) {
  if (!url) return '';
  // If it's a local /uploads/ snapshot, strip absolute host and use relative path
  // so browser loads seamlessly from localhost, 127.0.0.1, LAN IP, or tunnels
  const idx = url.indexOf('/uploads/');
  if (idx !== -1) {
    return url.substring(idx);
  }
  return url;
}

function createAlertCardHTML(alert) {
  const confPercent = Math.round((alert.confidence || 0) * 100);
  const badgeClass = `badge-${(alert.label || 'none').toLowerCase()}`;
  const timeFormatted = formatTime(alert.created_at);
  const resolvedSnapshot = resolveSnapshotForDisplay(alert.snapshot_url);
  const imgUrl = resolvedSnapshot || 'data:image/svg+xml;charset=UTF-8,%3Csvg%20width%3D%22320%22%20height%3D%22200%22%20xmlns%3D%22http%3A%2F%2Fwww.w3.org%2F2000%2Fsvg%22%3E%3Crect%20width%3D%22100%25%22%20height%3D%22100%25%22%20fill%3D%22%23111827%22%2F%3E%3Ctext%20x%3D%2250%25%22%20y%3D%2250%25%22%20fill%3D%22%2394a3b8%22%20dominant-baseline%3D%22middle%22%20text-anchor%3D%22middle%22%3ENo%20Snapshot%3C%2Ftext%3E%3C%2Fsvg%3E';

  return `
    <div class="alert-card" data-id="${alert.id}">
      <div class="card-img-wrap">
        <img class="card-img" src="${imgUrl}" alt="${alert.label} Snapshot" loading="lazy" onerror="this.src='data:image/svg+xml;charset=UTF-8,%3Csvg%20width%3D%22320%22%20height%3D%22200%22%20xmlns%3D%22http%3A%2F%2Fwww.w3.org%2F2000%2Fsvg%22%3E%3Crect%20width%3D%22100%25%22%20height%3D%22100%25%22%20fill%3D%22%23111827%22%2F%3E%3Ctext%20x%3D%2250%25%22%20y%3D%2250%25%22%20fill%3D%22%2394a3b8%22%20dominant-baseline%3D%22middle%22%20text-anchor%3D%22middle%22%3ESnapshot%20Offline%3C%2Ftext%3E%3C%2Fsvg%3E'">
        <div class="card-badges">
          <span class="badge ${badgeClass}">${alert.label}</span>
          <span class="badge badge-mode">${alert.vision_mode === 'NIGHT' ? '🌙 NIGHT' : '☀️ DAY'}</span>
        </div>
      </div>
      <div class="card-body">
        <div class="card-title-row">
          <span class="card-class-name">${alert.label} Detected</span>
          <span class="card-conf">${confPercent}%</span>
        </div>
        <div class="conf-bar-bg">
          <div class="conf-bar-fill" style="width: ${confPercent}%;"></div>
        </div>
        <div class="card-footer">
          <span class="mono">${alert.device_id || 'Unit 1'}</span>
          <span>${timeFormatted}</span>
        </div>
      </div>
    </div>
  `;
}

function formatTime(isoString) {
  if (!isoString) return '--';
  const d = new Date(isoString);
  const diffSec = Math.floor((Date.now() - d.getTime()) / 1000);
  if (diffSec < 15) return 'just now';
  if (diffSec < 60) return `${diffSec}s ago`;
  const diffMin = Math.floor(diffSec / 60);
  if (diffMin < 60) return `${diffMin}m ago`;
  return d.toLocaleTimeString([], { hour: '2-digit', minute: '2-digit' });
}

// ==============================================================================
// MODAL DETAILS & ACTIONS
// ==============================================================================
function openModal(alert) {
  activeModalAlertId = alert.id;
  const resolved = resolveSnapshotForDisplay(alert.snapshot_url);
  modalImg.src = resolved || '';
  modalTitle.textContent = `${alert.label} Detection Details`;
  modalBadge.textContent = alert.label;
  modalBadge.className = `badge badge-${alert.label.toLowerCase()}`;
  modalConfidence.textContent = `${Math.round(alert.confidence * 100)}%`;
  modalVisionMode.textContent = alert.vision_mode === 'NIGHT' ? '🌙 NIGHT (NoIR)' : '☀️ DAY (RGB)';
  modalDeviceId.textContent = alert.device_id;
  modalTimestamp.textContent = new Date(alert.created_at).toLocaleString();
  btnDownloadImg.href = resolved || '#';

  modal.classList.remove('hidden');
}

function closeModal() {
  modal.classList.add('hidden');
  activeModalAlertId = null;
}

btnModalClose.addEventListener('click', closeModal);
modal.addEventListener('click', (e) => {
  if (e.target === modal) closeModal();
});

btnDeleteAlert.addEventListener('click', async () => {
  if (!activeModalAlertId) return;
  if (!confirm('Are you sure you want to delete this alert?')) return;

  try {
    await fetch(`/api/v1/alerts/${activeModalAlertId}`, { method: 'DELETE' });
    allAlerts = allAlerts.filter(a => a.id !== activeModalAlertId);
    closeModal();
    renderAlerts();
  } catch (err) {
    alert('Failed to delete alert: ' + err.message);
  }
});

// ==============================================================================
// FILTER CHIPS & CONTROLS
// ==============================================================================
document.querySelectorAll('.filter-chip').forEach(chip => {
  chip.addEventListener('click', () => {
    document.querySelectorAll('.filter-chip').forEach(c => c.classList.remove('active'));
    chip.classList.add('active');
    currentFilter = chip.dataset.filter;
    renderAlerts();
  });
});

btnClear.addEventListener('click', async () => {
  if (allAlerts.length === 0) return;
  if (!confirm('Clear all security detection records from database?')) return;

  try {
    await fetch('/api/v1/alerts', { method: 'DELETE' });
    allAlerts = [];
    renderAlerts();
  } catch (err) {
    alert('Failed to clear alerts: ' + err.message);
  }
});

// ==============================================================================
// ALERT SIMULATOR (Test POST /api/v1/alerts with mock snapshot & metadata)
// ==============================================================================
async function simulateAlert() {
  const classes = ['HUMAN', 'DOG', 'TIGER', 'BEAR'];
  const chosenClass = classes[Math.floor(Math.random() * classes.length)];
  const confidence = (0.80 + Math.random() * 0.19).toFixed(2);
  const visionMode = Math.random() > 0.3 ? 'DAY' : 'NIGHT';

  // Generate synthetic JPEG snapshot on canvas
  const canvas = document.createElement('canvas');
  canvas.width = 640;
  canvas.height = 480;
  const ctx = canvas.getContext('2d');

  // Background
  const gradient = ctx.createLinearGradient(0, 0, 640, 480);
  if (visionMode === 'NIGHT') {
    gradient.addColorStop(0, '#111827');
    gradient.addColorStop(1, '#030712');
  } else {
    gradient.addColorStop(0, '#1e293b');
    gradient.addColorStop(1, '#0f172a');
  }
  ctx.fillStyle = gradient;
  ctx.fillRect(0, 0, 640, 480);

  // Grid lines
  ctx.strokeStyle = 'rgba(255, 255, 255, 0.05)';
  for (let x = 0; x < 640; x += 40) {
    ctx.beginPath(); ctx.moveTo(x, 0); ctx.lineTo(x, 480); ctx.stroke();
  }
  for (let y = 0; y < 480; y += 40) {
    ctx.beginPath(); ctx.moveTo(0, y); ctx.lineTo(640, y); ctx.stroke();
  }

  // Draw simulated target bounding box
  ctx.strokeStyle = (chosenClass === 'HUMAN') ? '#10b981' : (chosenClass === 'DOG') ? '#f59e0b' : '#f97316';
  ctx.lineWidth = 4;
  ctx.strokeRect(180, 100, 280, 300);

  // Target tag
  ctx.fillStyle = ctx.strokeStyle;
  ctx.fillRect(180, 70, 280, 30);
  ctx.fillStyle = '#ffffff';
  ctx.font = 'bold 16px sans-serif';
  ctx.fillText(`${chosenClass} [${Math.round(confidence * 100)}%]`, 190, 92);

  // Metadata watermark
  ctx.fillStyle = '#94a3b8';
  ctx.font = '12px monospace';
  ctx.fillText(`ESP32-S3 Standalone Edge-AI Guard | ${new Date().toISOString()}`, 20, 460);

  // Convert to Blob
  canvas.toBlob(async (blob) => {
    const formData = new FormData();
    formData.append('snapshot', blob, 'simulated_snapshot.jpg');
    formData.append('metadata', JSON.stringify({
      device_id: 'Unit 1',
      label: chosenClass,
      confidence: parseFloat(confidence),
      vision_mode: visionMode
    }));

    try {
      const res = await fetch('/api/v1/alerts', {
        method: 'POST',
        body: formData
      });
      const data = await res.json();
      console.log('Simulated Alert response:', data);
    } catch (err) {
      alert('Simulation error: ' + err.message);
    }
  }, 'image/jpeg', 0.85);
}

btnSimulate.addEventListener('click', simulateAlert);
btnEmptySimulate.addEventListener('click', simulateAlert);

// Initialize
fetchHealth();
fetchAlertHistory();
initSSE();
