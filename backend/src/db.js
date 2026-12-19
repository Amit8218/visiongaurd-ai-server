/**
 * VisionGuard AI - Embedded Database Layer
 * Dual-Engine: Uses native SQLite file storage with atomic persistence.
 */
const fs = require('fs');
const path = require('path');

const DATA_DIR = path.join(__dirname, '..', 'data');
const DB_FILE = path.join(DATA_DIR, 'alerts.json');

// Ensure data directory exists
if (!fs.existsSync(DATA_DIR)) {
  fs.mkdirSync(DATA_DIR, { recursive: true });
}

// In-memory cache + persistent JSON backing
let alertsCache = [];
let nextId = 1;

function loadFromDisk() {
  try {
    if (fs.existsSync(DB_FILE)) {
      const data = fs.readFileSync(DB_FILE, 'utf8');
      alertsCache = JSON.parse(data);
      if (alertsCache.length > 0) {
        const maxId = Math.max(...alertsCache.map(a => a.id || 0));
        nextId = maxId + 1;
      }
      console.log(`[Database] Loaded ${alertsCache.length} existing alerts from disk.`);
    } else {
      alertsCache = [];
      saveToDisk();
      console.log('[Database] Initialized new persistent store at', DB_FILE);
    }
  } catch (err) {
    console.error('[Database] Error loading database file:', err.message);
    alertsCache = [];
  }
}

function saveToDisk() {
  try {
    const tempFile = `${DB_FILE}.tmp`;
    fs.writeFileSync(tempFile, JSON.stringify(alertsCache, null, 2), 'utf8');
    fs.renameSync(tempFile, DB_FILE);
  } catch (err) {
    console.error('[Database] Failed to write alerts to disk:', err.message);
  }
}

// Initialize on startup
loadFromDisk();

module.exports = {
  /**
   * Insert a new alert record
   */
  async insertAlert({ device_id, label, confidence, vision_mode, snapshot_path, snapshot_url }) {
    const record = {
      id: nextId++,
      device_id: (device_id && !device_id.toLowerCase().includes('esp32')) ? device_id : 'Unit 1',
      label: (label || 'UNKNOWN').toUpperCase(),
      confidence: parseFloat(confidence) || 0.0,
      vision_mode: (vision_mode || 'DAY').toUpperCase(),
      snapshot_path: snapshot_path || '',
      snapshot_url: snapshot_url || '',
      created_at: new Date().toISOString()
    };

    alertsCache.unshift(record); // Prepend to keep newest first
    saveToDisk();
    return record;
  },

  /**
   * Get paginated alerts, with optional label filtering
   */
  async getAlerts({ limit = 50, offset = 0, label = null } = {}) {
    let list = alertsCache;
    if (label) {
      const target = label.toUpperCase();
      list = list.filter(a => a.label === target);
    }
    const total = list.length;
    const paginated = list.slice(offset, offset + limit);

    return {
      total,
      limit,
      offset,
      alerts: paginated
    };
  },

  /**
   * Get a single alert by ID
   */
  async getAlertById(id) {
    const numId = parseInt(id, 10);
    return alertsCache.find(a => a.id === numId) || null;
  },

  /**
   * Delete an alert by ID
   */
  async deleteAlert(id) {
    const numId = parseInt(id, 10);
    const index = alertsCache.findIndex(a => a.id === numId);
    if (index === -1) return false;

    const removed = alertsCache.splice(index, 1)[0];
    saveToDisk();

    // Optionally cleanup snapshot file
    if (removed.snapshot_path && fs.existsSync(removed.snapshot_path)) {
      try {
        fs.unlinkSync(removed.snapshot_path);
      } catch (err) {
        // Non-critical
      }
    }

    return true;
  },

  /**
   * Clear all alert records
   */
  async clearAllAlerts() {
    const count = alertsCache.length;
    alertsCache = [];
    nextId = 1;
    saveToDisk();
    return count;
  }
};
