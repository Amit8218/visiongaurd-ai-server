/**
 * VisionGuard AI - Production Edge-AI Backend Server
 * Handles multipart snapshot ingestion from ESP32-S3, database records,
 * and FCM push notification dispatching to Android devices.
 */
require('dotenv').config();
const fs = require('fs');
const path = require('path');
const express = require('express');
const cors = require('cors');
const multer = require('multer');

const db = require('./db');
const fcm = require('./fcm');

const app = express();
const PORT = process.env.PORT || 5000;

// ==============================================================================
// DIRECTORIES & STORAGE SETUP
// ==============================================================================
const UPLOADS_DIR = path.join(__dirname, '..', 'uploads');
const SNAPSHOTS_DIR = path.join(UPLOADS_DIR, 'snapshots');

if (!fs.existsSync(SNAPSHOTS_DIR)) {
  fs.mkdirSync(SNAPSHOTS_DIR, { recursive: true });
}

const storage = multer.diskStorage({
  destination: function (req, file, cb) {
    cb(null, SNAPSHOTS_DIR);
  },
  filename: function (req, file, cb) {
    const timestamp = new Date().toISOString().replace(/[-:T.]/g, '').slice(0, 14);
    const rand = Math.floor(1000 + Math.random() * 9000);
    cb(null, `snapshot_${timestamp}_${rand}.jpg`);
  }
});

const upload = multer({
  storage,
  limits: { fileSize: 5 * 1024 * 1024 } // 5MB limit
});

// ==============================================================================
// MIDDLEWARE & STATIC ASSETS
// ==============================================================================
app.use(cors());
app.use(express.json());
app.use(express.urlencoded({ extended: true }));

// Serve snapshot images statically
app.use('/uploads', express.static(UPLOADS_DIR));

// Serve Web Live Dashboard
app.use(express.static(path.join(__dirname, '..', 'public')));

// Server-Sent Events (SSE) Client Pool for Live Dashboard
const sseClients = new Set();

function broadcastSSE(data) {
  const payload = `data: ${JSON.stringify(data)}\n\n`;
  for (const client of sseClients) {
    try {
      client.write(payload);
    } catch (err) {
      sseClients.delete(client);
    }
  }
}

// ==============================================================================
// API ROUTES
// ==============================================================================

/**
 * Health check endpoint
 */
app.get('/api/v1/health', async (req, res) => {
  const alertStats = await db.getAlerts({ limit: 1 });
  res.json({
    status: 'healthy',
    timestamp: new Date().toISOString(),
    fcmConfigured: fcm.isConfigured(),
    totalAlerts: alertStats.total,
    storageDir: SNAPSHOTS_DIR
  });
});

/**
 * SSE Real-Time Stream for live web monitor
 */
app.get('/api/v1/stream', (req, res) => {
  res.setHeader('Content-Type', 'text/event-stream');
  res.setHeader('Cache-Control', 'no-cache');
  res.setHeader('Connection', 'keep-alive');
  res.flushHeaders();

  sseClients.add(res);
  res.write(`data: ${JSON.stringify({ type: 'CONNECTED', clientsCount: sseClients.size })}\n\n`);

  req.on('close', () => {
    sseClients.delete(res);
  });
});

/**
 * Ingestion Endpoint: POST /api/v1/alerts
 * Accepts multipart/form-data with field "metadata" and "snapshot"
 */
app.post('/api/v1/alerts', upload.single('snapshot'), async (req, res) => {
  try {
    let metadata = {};

    // 1. Parse metadata field (JSON string or body fields)
    if (req.body.metadata) {
      try {
        metadata = typeof req.body.metadata === 'string'
          ? JSON.parse(req.body.metadata)
          : req.body.metadata;
      } catch (err) {
        console.warn('[Server] Metadata JSON parse error:', err.message);
      }
    }

    const raw_dev = metadata.device_id || req.body.device_id || 'Unit 1';
    const device_id = (raw_dev && !raw_dev.toLowerCase().includes('esp32')) ? raw_dev : 'Unit 1';
    const label = (metadata.label || req.body.label || 'HUMAN').toUpperCase();
    const confidence = parseFloat(metadata.confidence || req.body.confidence || 0.90);
    const vision_mode = (metadata.vision_mode || req.body.vision_mode || 'DAY').toUpperCase();

    // 2. Validate uploaded snapshot file
    let snapshot_path = '';
    let snapshot_filename = '';

    if (req.file) {
      snapshot_path = req.file.path;
      snapshot_filename = req.file.filename;
    } else {
      console.warn('[Server] No snapshot file received in multipart request.');
    }

    // 3. Construct public accessible snapshot URL
    const host = req.get('host');
    const protocol = req.protocol;
    const baseUrl = process.env.SERVER_BASE_URL || `${protocol}://${host}`;
    const snapshot_url = snapshot_filename
      ? `${baseUrl}/uploads/snapshots/${snapshot_filename}`
      : '';

    // 4. Save record to persistent database
    const alertRecord = await db.insertAlert({
      device_id,
      label,
      confidence,
      vision_mode,
      snapshot_path,
      snapshot_url
    });

    console.log(`[ALERT RECEIVED] #${alertRecord.id} | Class: ${label} | Conf: ${(confidence * 100).toFixed(1)}% | Node: ${device_id} | Mode: ${vision_mode}`);

    // 5. Trigger Firebase Cloud Messaging (FCM) Push
    const fcmResult = await fcm.sendSecurityAlert({
      alert_id: alertRecord.id,
      label: alertRecord.label,
      confidence: alertRecord.confidence,
      vision_mode: alertRecord.vision_mode,
      device_id: alertRecord.device_id,
      snapshot_url: alertRecord.snapshot_url,
      created_at: alertRecord.created_at
    });

    // 6. Broadcast to live SSE web clients
    broadcastSSE({
      type: 'NEW_ALERT',
      alert: alertRecord
    });

    return res.status(201).json({
      success: true,
      message: 'Alert processed and broadcast successfully',
      alert: alertRecord,
      fcm: fcmResult
    });
  } catch (err) {
    console.error('[Server] Internal Error in /api/v1/alerts:', err);
    return res.status(500).json({
      success: false,
      error: err.message
    });
  }
});

/**
 * Get paginated alert history: GET /api/v1/alerts
 */
app.get('/api/v1/alerts', async (req, res) => {
  try {
    const limit = Math.min(parseInt(req.query.limit, 10) || 50, 100);
    const offset = parseInt(req.query.offset, 10) || 0;
    const label = req.query.label || null;

    const result = await db.getAlerts({ limit, offset, label });
    return res.json({
      success: true,
      ...result
    });
  } catch (err) {
    console.error('[Server] Error fetching alerts:', err);
    return res.status(500).json({ success: false, error: err.message });
  }
});

/**
 * Get single alert details: GET /api/v1/alerts/:id
 */
app.get('/api/v1/alerts/:id', async (req, res) => {
  try {
    const alert = await db.getAlertById(req.params.id);
    if (!alert) {
      return res.status(404).json({ success: false, message: 'Alert not found' });
    }
    return res.json({ success: true, alert });
  } catch (err) {
    return res.status(500).json({ success: false, error: err.message });
  }
});

/**
 * Delete a single alert: DELETE /api/v1/alerts/:id
 */
app.delete('/api/v1/alerts/:id', async (req, res) => {
  try {
    const deleted = await db.deleteAlert(req.params.id);
    if (!deleted) {
      return res.status(404).json({ success: false, message: 'Alert not found' });
    }
    broadcastSSE({ type: 'ALERT_DELETED', id: req.params.id });
    return res.json({ success: true, message: 'Alert removed' });
  } catch (err) {
    return res.status(500).json({ success: false, error: err.message });
  }
});

/**
 * Clear all alerts: DELETE /api/v1/alerts
 */
app.delete('/api/v1/alerts', async (req, res) => {
  try {
    const count = await db.clearAllAlerts();
    broadcastSSE({ type: 'ALERTS_CLEARED' });
    return res.json({ success: true, count, message: 'All alerts cleared' });
  } catch (err) {
    return res.status(500).json({ success: false, error: err.message });
  }
});

// ==============================================================================
// START SERVER
// ==============================================================================
app.listen(PORT, '0.0.0.0', () => {
  console.log('================================================================');
  console.log(`🛡️  VisionGuard AI Backend Server running at http://0.0.0.0:${PORT}`);
  console.log(`📡 Ingestion endpoint: POST http://<YOUR_IP>:${PORT}/api/v1/alerts`);
  console.log(`📊 History endpoint:   GET  http://<YOUR_IP>:${PORT}/api/v1/alerts`);
  console.log(`🌐 Live Dashboard:    http://localhost:${PORT}`);
  console.log('================================================================');
});
