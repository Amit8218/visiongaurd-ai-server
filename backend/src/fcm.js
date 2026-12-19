/**
 * VisionGuard AI - Firebase Cloud Messaging (FCM) Service
 * Broadcasts rich BigPicture notifications to topic: 'security_alerts'
 */
const fs = require('fs');
const path = require('path');
const admin = require('firebase-admin');

let firebaseInitialized = false;
const TOPIC_NAME = process.env.FCM_ALERT_TOPIC || 'security_alerts';
const serviceAccountPath = process.env.FIREBASE_SERVICE_ACCOUNT || path.join(__dirname, '..', 'serviceAccountKey.json');

function initFirebase() {
  if (firebaseInitialized) return;

  const resolvedPath = path.isAbsolute(serviceAccountPath)
    ? serviceAccountPath
    : path.join(process.cwd(), serviceAccountPath);

  if (fs.existsSync(resolvedPath)) {
    try {
      const serviceAccount = require(resolvedPath);
      admin.initializeApp({
        credential: admin.credential.cert(serviceAccount)
      });
      firebaseInitialized = true;
      console.log(`[FCM] Firebase Admin SDK initialized successfully with credentials from ${resolvedPath}`);
    } catch (err) {
      console.error('[FCM] Failed to initialize Firebase with serviceAccountKey:', err.message);
    }
  } else {
    console.warn('---------------------------------------------------------------------------------');
    console.warn(`[FCM] NOTICE: 'serviceAccountKey.json' not found at: ${resolvedPath}`);
    console.warn('[FCM] Running in SIMULATION MODE. Live FCM dispatches will be simulated.');
    console.warn('[FCM] To enable real device notifications:');
    console.warn('      1. Go to Firebase Console -> Project Settings -> Service Accounts');
    console.warn('      2. Click "Generate new private key"');
    console.warn(`      3. Save the JSON file as '${path.join('backend', 'serviceAccountKey.json')}'`);
    console.warn('---------------------------------------------------------------------------------');
  }
}

// Attempt initialization
initFirebase();

module.exports = {
  isConfigured() {
    return firebaseInitialized;
  },

  /**
   * Send an alert push notification to the FCM topic
   */
  async sendSecurityAlert({ alert_id, label, confidence, vision_mode, snapshot_url, device_id, created_at }) {
    const confPercent = Math.round(confidence * 100);
    const title = `🚨 Security Alert: ${label} Detected!`;
    const body = `Confidence: ${confPercent}% on ${device_id} (${vision_mode} Mode)`;

    const message = {
      topic: TOPIC_NAME,
      notification: {
        title,
        body,
        imageUrl: snapshot_url
      },
      data: {
        alert_id: String(alert_id),
        label: String(label),
        confidence: String(confidence),
        vision_mode: String(vision_mode),
        device_id: String(device_id),
        snapshot_url: String(snapshot_url),
        timestamp: String(created_at)
      },
      android: {
        priority: 'high',
        notification: {
          channelId: 'security_alerts_channel',
          sound: 'default',
          imageUrl: snapshot_url,
          defaultSound: true,
          defaultVibrateTimings: true
        }
      }
    };

    if (firebaseInitialized) {
      try {
        const response = await admin.messaging().send(message);
        console.log(`[FCM] Successfully broadcast message to topic '${TOPIC_NAME}'. Message ID: ${response}`);
        return { success: true, messageId: response, simulated: false };
      } catch (err) {
        console.error('[FCM] Error broadcasting to topic:', err.message);
        return { success: false, error: err.message, simulated: false };
      }
    } else {
      console.log(`[FCM-SIMULATION] Broadcast triggered for topic: '${TOPIC_NAME}'`);
      console.log(`                 Title: "${title}"`);
      console.log(`                 Image: ${snapshot_url}`);
      return { success: true, messageId: `mock_fcm_${Date.now()}`, simulated: true };
    }
  }
};
