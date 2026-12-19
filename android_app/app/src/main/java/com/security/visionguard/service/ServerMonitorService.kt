package com.security.visionguard.service

import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.Context
import android.content.Intent
import android.content.pm.ServiceInfo
import android.os.Build
import android.os.IBinder
import android.util.Log
import androidx.core.app.NotificationCompat
import com.google.gson.Gson
import com.google.gson.JsonObject
import com.security.visionguard.R
import com.security.visionguard.VisionGuardApp
import com.security.visionguard.api.ApiClient
import com.security.visionguard.model.AlertItem
import com.security.visionguard.ui.MainActivity
import com.security.visionguard.util.AppPreferences
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.delay
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import okhttp3.Request
import okhttp3.Response
import okhttp3.sse.EventSource
import okhttp3.sse.EventSourceListener
import okhttp3.sse.EventSources

class ServerMonitorService : Service() {

    companion object {
        private const val TAG = "ServerMonitorService"
        private const val FOREGROUND_NOTIFICATION_ID = 9001
        private const val MONITOR_CHANNEL_ID = "visionguard_monitor_silent"
        const val ACTION_CONNECTION_STATUS = "com.security.visionguard.ACTION_CONNECTION_STATUS"
        const val EXTRA_STATUS = "extra_status" // "CONNECTED", "CONNECTING", "DISCONNECTED"
    }

    private val serviceScope = CoroutineScope(Dispatchers.IO + Job())
    private var eventSource: EventSource? = null
    private var pollingJob: Job? = null
    private lateinit var prefs: AppPreferences
    private val gson = Gson()

    override fun onCreate() {
        super.onCreate()
        prefs = AppPreferences(this)
        if (!prefs.isAuthorized || prefs.accessKey.isBlank()) {
            stopSelf()
            return
        }
        createMonitorNotificationChannel()
        tryStartForeground()
        startMonitoring()
    }

    private fun createMonitorNotificationChannel() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
            val channel = NotificationChannel(
                MONITOR_CHANNEL_ID,
                "VisionGuard Background Monitor",
                NotificationManager.IMPORTANCE_LOW
            ).apply {
                description = "Keeps connection open to VisionGuard Server for live alerts"
                setShowBadge(false)
            }
            val manager = getSystemService(Context.NOTIFICATION_SERVICE) as NotificationManager
            manager.createNotificationChannel(channel)
        }
    }

    private fun tryStartForeground() {
        try {
            val notification = buildForegroundNotification("VisionGuard: Active Monitor")
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                startForeground(
                    FOREGROUND_NOTIFICATION_ID,
                    notification,
                    ServiceInfo.FOREGROUND_SERVICE_TYPE_DATA_SYNC
                )
            } else {
                startForeground(FOREGROUND_NOTIFICATION_ID, notification)
            }
        } catch (e: Throwable) {
            Log.w(TAG, "Foreground start failed (running as background service): ${e.message}")
        }
    }

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        return START_STICKY
    }

    override fun onBind(intent: Intent?): IBinder? = null

    override fun onDestroy() {
        super.onDestroy()
        eventSource?.cancel()
        pollingJob?.cancel()
        broadcastStatus("DISCONNECTED")
    }

    private fun startMonitoring() {
        connectSseStream()
        startFastPolling()
    }

    private fun connectSseStream() {
        serviceScope.launch {
            val serverBase = prefs.serverUrl.trimEnd('/')
            val streamUrl = "$serverBase/api/v1/stream"
            Log.d(TAG, "Connecting SSE Stream to: $streamUrl")
            broadcastStatus("CONNECTING")

            val request = Request.Builder()
                .url(streamUrl)
                .addHeader("Accept", "text/event-stream")
                .addHeader("X-Access-Key", prefs.accessKey)
                .build()

            val factory = EventSources.createFactory(ApiClient.getOkHttpClient())
            eventSource = factory.newEventSource(request, object : EventSourceListener() {
                override fun onOpen(eventSource: EventSource, response: Response) {
                    Log.i(TAG, "✅ SSE Stream Connected to VisionGuard Server!")
                    broadcastStatus("CONNECTED")
                    updateForegroundNotification("Active: Monitoring ${prefs.serverUrl}")
                }

                override fun onEvent(eventSource: EventSource, id: String?, type: String?, data: String) {
                    Log.d(TAG, "SSE Event Received: $data")
                    handleSseData(data)
                }

                override fun onClosed(eventSource: EventSource) {
                    Log.w(TAG, "SSE Stream Closed by Server")
                    broadcastStatus("DISCONNECTED")
                    scheduleReconnect()
                }

                override fun onFailure(eventSource: EventSource, t: Throwable?, response: Response?) {
                    Log.e(TAG, "SSE Stream Connection Failure: ${t?.message}")
                    broadcastStatus("DISCONNECTED")
                    updateForegroundNotification("Reconnecting to ${prefs.serverUrl}...")
                    scheduleReconnect()
                }
            })
        }
    }

    private fun handleSseData(data: String) {
        try {
            val jsonObj = gson.fromJson(data, JsonObject::class.java)
            val type = jsonObj.get("type")?.asString ?: ""

            if (type == "NEW_ALERT" && jsonObj.has("alert")) {
                val alertItem = gson.fromJson(jsonObj.get("alert"), AlertItem::class.java)
                onNewAlertDiscovered(alertItem)
            }
        } catch (e: Exception) {
            Log.e(TAG, "Error parsing SSE data: ${e.message}")
        }
    }

    private fun startFastPolling() {
        pollingJob?.cancel()
        pollingJob = serviceScope.launch {
            while (isActive) {
                delay(2500) // Fast 2.5s poll guarantees instant detection
                try {
                    val service = ApiClient.getService(this@ServerMonitorService)
                    val response = service.getAlerts(limit = 1)
                    if (response.success && response.alerts.isNotEmpty()) {
                        val latest = response.alerts.first()
                        val lastNotified = prefs.lastNotifiedAlertId
                        if (lastNotified > 0 && latest.id > lastNotified) {
                            onNewAlertDiscovered(latest)
                        } else if (lastNotified == 0L) {
                            prefs.lastNotifiedAlertId = latest.id
                        }
                    }
                } catch (e: Exception) {
                    // Server might be temporarily unreachable, ignore
                }
            }
        }
    }

    private fun onNewAlertDiscovered(alert: AlertItem) {
        if (alert.id <= prefs.lastNotifiedAlertId) {
            return
        }

        prefs.lastNotifiedAlertId = alert.id
        Log.i(TAG, "🚨 [NEW ALERT DETECTED] #${alert.id} ${alert.label} (${alert.getFormattedConfidence()})")

        // 1. Drop rich notification with image
        serviceScope.launch {
            AlertNotificationHelper.showNotification(this@ServerMonitorService, alert)
        }

        // 2. Broadcast to UI so MainActivity prepends card live
        val alertIntent = Intent(VisionGuardApp.ACTION_NEW_ALERT).apply {
            putExtra(VisionGuardApp.EXTRA_ALERT_ITEM, alert)
            setPackage(packageName)
        }
        sendBroadcast(alertIntent)
    }

    private fun scheduleReconnect() {
        serviceScope.launch {
            delay(4000)
            if (prefs.isLiveMonitorEnabled) {
                connectSseStream()
            }
        }
    }

    private fun broadcastStatus(status: String) {
        val intent = Intent(ACTION_CONNECTION_STATUS).apply {
            putExtra(EXTRA_STATUS, status)
            setPackage(packageName)
        }
        sendBroadcast(intent)
    }

    private fun buildForegroundNotification(statusText: String): Notification {
        val openIntent = Intent(this, MainActivity::class.java)
        val pendingIntent = PendingIntent.getActivity(
            this,
            0,
            openIntent,
            PendingIntent.FLAG_UPDATE_CURRENT or PendingIntent.FLAG_IMMUTABLE
        )

        return NotificationCompat.Builder(this, MONITOR_CHANNEL_ID)
            .setSmallIcon(R.drawable.ic_notification)
            .setContentTitle("VisionGuard AI Live Monitor")
            .setContentText(statusText)
            .setPriority(NotificationCompat.PRIORITY_LOW)
            .setOngoing(true)
            .setContentIntent(pendingIntent)
            .build()
    }

    private fun updateForegroundNotification(statusText: String) {
        try {
            val notification = buildForegroundNotification(statusText)
            val manager = getSystemService(NOTIFICATION_SERVICE) as NotificationManager
            manager.notify(FOREGROUND_NOTIFICATION_ID, notification)
        } catch (e: Exception) {
            // Ignore
        }
    }
}
