package com.security.visionguard.fcm

import android.content.Intent
import android.os.Build
import android.util.Log
import com.google.firebase.messaging.FirebaseMessagingService
import com.google.firebase.messaging.RemoteMessage
import com.security.visionguard.VisionGuardApp
import com.security.visionguard.api.ApiClient
import com.security.visionguard.api.VerifyKeyRequest
import com.security.visionguard.model.AlertItem
import com.security.visionguard.service.AlertNotificationHelper
import com.security.visionguard.util.AppPreferences
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch

class SecurityFirebaseMessagingService : FirebaseMessagingService() {

    companion object {
        private const val TAG = "SecurityFCMService"
    }

    private val serviceScope = CoroutineScope(Dispatchers.IO)

    override fun onNewToken(token: String) {
        super.onNewToken(token)
        Log.i(TAG, "New FCM Device Token: $token")
        val prefs = AppPreferences(applicationContext)
        prefs.fcmToken = token
        if (prefs.isAuthorized && prefs.accessKey.isNotBlank()) {
            serviceScope.launch {
                try {
                    ApiClient.getService(applicationContext).verifyAccessKey(
                        VerifyKeyRequest(
                            access_key = prefs.accessKey,
                            fcm_token = token,
                            device_name = "${Build.MANUFACTURER} ${Build.MODEL}".trim()
                        )
                    )
                } catch (e: Exception) {
                    Log.w(TAG, "Failed to refresh authorized FCM token: ${e.message}")
                }
            }
        }
    }

    override fun onMessageReceived(remoteMessage: RemoteMessage) {
        super.onMessageReceived(remoteMessage)
        val prefs = AppPreferences(this)
        if (!prefs.isAuthorized || prefs.accessKey.isBlank()) {
            Log.w(TAG, "Ignoring FCM notification on unauthorized device.")
            return
        }
        Log.i(TAG, "FCM Message Received from: ${remoteMessage.from}")

        val data = remoteMessage.data
        val alertId = data["alert_id"]?.toLongOrNull() ?: System.currentTimeMillis()
        val label = data["label"] ?: remoteMessage.notification?.title?.substringAfter(":")?.substringBefore("Detected")?.trim() ?: "TARGET"
        val confidence = data["confidence"]?.toFloatOrNull() ?: 0.90f
        val visionMode = data["vision_mode"] ?: "DAY"
        val deviceId = data["device_id"] ?: "Unit 1"
        val snapshotUrl = data["snapshot_url"] ?: remoteMessage.notification?.imageUrl?.toString() ?: ""
        val timestamp = data["timestamp"] ?: ""

        val alertItem = AlertItem(
            id = alertId,
            device_id = deviceId,
            label = label,
            confidence = confidence,
            vision_mode = visionMode,
            snapshot_path = null,
            snapshot_url = snapshotUrl,
            created_at = timestamp
        )

        if (alertId > prefs.lastNotifiedAlertId) {
            prefs.lastNotifiedAlertId = alertId

            serviceScope.launch {
                AlertNotificationHelper.showNotification(applicationContext, alertItem)
            }

            // Broadcast to MainActivity
            val alertIntent = Intent(VisionGuardApp.ACTION_NEW_ALERT).apply {
                putExtra(VisionGuardApp.EXTRA_ALERT_ITEM, alertItem)
                setPackage(packageName)
            }
            sendBroadcast(alertIntent)
        }
    }
}
