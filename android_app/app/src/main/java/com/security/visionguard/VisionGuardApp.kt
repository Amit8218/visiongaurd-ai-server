package com.security.visionguard

import android.app.Application
import android.app.NotificationChannel
import android.app.NotificationManager
import android.content.Context
import android.content.Intent
import android.media.AudioAttributes
import android.media.RingtoneManager
import android.os.Build
import android.util.Log
import com.security.visionguard.service.ServerMonitorService
import com.security.visionguard.util.AppPreferences

class VisionGuardApp : Application() {

    companion object {
        const val TAG = "VisionGuardApp"
        const val CHANNEL_ID = "security_alerts_channel_v2"
        const val CHANNEL_NAME = "VisionGuard Security Alerts"
        const val ALERT_TOPIC = "security_alerts"
        const val ACTION_NEW_ALERT = "com.security.visionguard.ACTION_NEW_ALERT"
        const val EXTRA_ALERT_ITEM = "extra_alert_item"
    }

    override fun onCreate() {
        super.onCreate()
        com.security.visionguard.api.ApiClient.init(this)
        createNotificationChannel()
    }

    private fun createNotificationChannel() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
            val soundUri = RingtoneManager.getDefaultUri(RingtoneManager.TYPE_NOTIFICATION)
            val audioAttributes = AudioAttributes.Builder()
                .setContentType(AudioAttributes.CONTENT_TYPE_SONIFICATION)
                .setUsage(AudioAttributes.USAGE_NOTIFICATION_RINGTONE)
                .build()

            val channel = NotificationChannel(
                CHANNEL_ID,
                CHANNEL_NAME,
                NotificationManager.IMPORTANCE_HIGH
            ).apply {
                description = "Critical Real-time Intrusion & Wildlife Detections with Full Snapshot"
                enableLights(true)
                enableVibration(true)
                vibrationPattern = longArrayOf(0, 300, 150, 300)
                setSound(soundUri, audioAttributes)
            }

            val manager = getSystemService(Context.NOTIFICATION_SERVICE) as NotificationManager
            manager.createNotificationChannel(channel)
            Log.d(TAG, "Notification channel created: $CHANNEL_ID")
        }
    }
}
