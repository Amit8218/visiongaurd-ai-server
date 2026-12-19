package com.security.visionguard.service

import android.app.PendingIntent
import android.content.Context
import android.content.Intent
import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.RectF
import android.util.Log
import androidx.core.app.NotificationCompat
import androidx.core.app.NotificationManagerCompat
import com.bumptech.glide.Glide
import com.security.visionguard.R
import com.security.visionguard.VisionGuardApp
import com.security.visionguard.api.ApiClient
import com.security.visionguard.model.AlertItem
import com.security.visionguard.ui.AlertDetailActivity
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext
import kotlinx.coroutines.withTimeoutOrNull
import okhttp3.Request
import java.io.InputStream
import java.net.HttpURLConnection
import java.net.URL

object AlertNotificationHelper {

    private const val TAG = "AlertNotificationHelper"

    /**
     * Downloads the snapshot image from server and displays a rich BigPictureStyle notification.
     */
    suspend fun showNotification(context: Context, alertItem: AlertItem) = withContext(Dispatchers.IO) {
        val resolvedUrl = ApiClient.resolveSnapshotUrl(alertItem.snapshot_url, context)
        // Timeout image download to 3.5s max so notification is never stalled
        val bitmap = withTimeoutOrNull(3500) { fetchBitmap(context, resolvedUrl) }

        val title = "🚨 Unit 1: ${alertItem.label.uppercase()} Detected!"
        val body = "Alert from ${alertItem.device_id} | Confidence: ${alertItem.getFormattedConfidence()} (${alertItem.vision_mode} Mode)"

        val intent = Intent(context, AlertDetailActivity::class.java).apply {
            putExtra(VisionGuardApp.EXTRA_ALERT_ITEM, alertItem)
            flags = Intent.FLAG_ACTIVITY_NEW_TASK or Intent.FLAG_ACTIVITY_CLEAR_TOP
        }

        val notificationId = (alertItem.id % 100000).toInt().coerceAtLeast(1)

        val pendingIntent = PendingIntent.getActivity(
            context,
            notificationId,
            intent,
            PendingIntent.FLAG_UPDATE_CURRENT or PendingIntent.FLAG_IMMUTABLE
        )

        val builder = NotificationCompat.Builder(context, VisionGuardApp.CHANNEL_ID)
            .setSmallIcon(R.drawable.ic_notification)
            .setContentTitle(title)
            .setContentText(body)
            .setPriority(NotificationCompat.PRIORITY_MAX)
            .setCategory(NotificationCompat.CATEGORY_ALARM)
            .setAutoCancel(true)
            .setContentIntent(pendingIntent)
            .setDefaults(NotificationCompat.DEFAULT_ALL)

        // Expand Rich Snapshot in Notification Shade
        if (bitmap != null) {
            val bigPictureStyle = NotificationCompat.BigPictureStyle()
                .bigPicture(bitmap)
                .setBigContentTitle(title)
                .setSummaryText(body)
            builder.setStyle(bigPictureStyle)
            builder.setLargeIcon(bitmap)
        }

        try {
            val notificationManager = NotificationManagerCompat.from(context)
            notificationManager.notify(notificationId, builder.build())
            Log.i(TAG, "🚨 Notification successfully dropped for alert #${alertItem.id} (${alertItem.label})")
        } catch (e: SecurityException) {
            Log.w(TAG, "POST_NOTIFICATIONS permission not granted: ${e.message}")
        } catch (e: Exception) {
            Log.w(TAG, "Failed posting notification: ${e.message}")
        }
    }

    /**
     * Downloads bitmap using Glide or fallback OkHttp / HttpURLConnection.
     */
    fun fetchBitmap(context: Context, imageUrl: String): Bitmap? {
        if (imageUrl.isBlank()) return null
        return try {
            // First try Glide
            Glide.with(context.applicationContext)
                .asBitmap()
                .load(imageUrl)
                .submit()
                .get()
        } catch (e: Exception) {
            // Fallback to OkHttp direct download
            try {
                val client = ApiClient.getOkHttpClient()
                val request = Request.Builder().url(imageUrl).build()
                client.newCall(request).execute().use { response ->
                    if (response.isSuccessful) {
                        response.body?.byteStream()?.use { stream ->
                            BitmapFactory.decodeStream(stream)
                        }
                    } else null
                }
            } catch (err: Exception) {
                // Fallback to URLConnection
                try {
                    val url = URL(imageUrl)
                    val conn = url.openConnection() as HttpURLConnection
                    conn.connectTimeout = 6000
                    conn.readTimeout = 6000
                    conn.connect()
                    val input: InputStream = conn.inputStream
                    BitmapFactory.decodeStream(input)
                } catch (ex: Exception) {
                    Log.w(TAG, "Failed downloading image from $imageUrl: ${ex.message}")
                    null
                }
            }
        }
    }

    /**
     * Drops a simulated test notification with synthetic snapshot image.
     */
    suspend fun showTestNotification(context: Context) {
        val testAlert = AlertItem(
            id = System.currentTimeMillis(),
            device_id = "Unit 1",
            label = "HUMAN",
            confidence = 0.968f,
            vision_mode = "DAY",
            snapshot_url = "",
            created_at = "Just now"
        )

        // Create a synthetic banner bitmap if offline
        val testBitmap = createSampleBitmap("VisionGuard AI: Target Detected")
        val title = "🚨 Unit 1: HUMAN Detected!"
        val body = "Alert from Unit 1 | Confidence: 96.8% (DAY Mode)"

        val intent = Intent(context, AlertDetailActivity::class.java).apply {
            putExtra(VisionGuardApp.EXTRA_ALERT_ITEM, testAlert)
            flags = Intent.FLAG_ACTIVITY_NEW_TASK or Intent.FLAG_ACTIVITY_CLEAR_TOP
        }

        val testId = (testAlert.id % 100000).toInt().coerceAtLeast(1)

        val pendingIntent = PendingIntent.getActivity(
            context,
            testId,
            intent,
            PendingIntent.FLAG_UPDATE_CURRENT or PendingIntent.FLAG_IMMUTABLE
        )

        val builder = NotificationCompat.Builder(context, VisionGuardApp.CHANNEL_ID)
            .setSmallIcon(R.drawable.ic_notification)
            .setContentTitle(title)
            .setContentText(body)
            .setPriority(NotificationCompat.PRIORITY_MAX)
            .setAutoCancel(true)
            .setContentIntent(pendingIntent)
            .setStyle(
                NotificationCompat.BigPictureStyle()
                    .bigPicture(testBitmap)
                    .setBigContentTitle(title)
                    .setSummaryText(body)
            )
            .setLargeIcon(testBitmap)
            .setDefaults(NotificationCompat.DEFAULT_ALL)

        try {
            val notificationManager = NotificationManagerCompat.from(context)
            notificationManager.notify(testId, builder.build())
        } catch (e: SecurityException) {
            Log.w(TAG, "Permission denied for test notification: ${e.message}")
        }
    }

    private fun createSampleBitmap(text: String): Bitmap {
        val width = 640
        val height = 360
        val bitmap = Bitmap.createBitmap(width, height, Bitmap.Config.ARGB_8888)
        val canvas = Canvas(bitmap)

        // Dark background
        val bgPaint = Paint().apply { color = Color.parseColor("#0F172A") }
        canvas.drawRect(0f, 0f, width.toFloat(), height.toFloat(), bgPaint)

        // Green detection box
        val boxPaint = Paint().apply {
            color = Color.parseColor("#10B981")
            style = Paint.Style.STROKE
            strokeWidth = 6f
        }
        canvas.drawRoundRect(RectF(120f, 40f, 520f, 320f), 16f, 16f, boxPaint)

        // Text
        val textPaint = Paint().apply {
            color = Color.WHITE
            textSize = 28f
            isAntiAlias = true
            textAlign = Paint.Align.CENTER
        }
        canvas.drawText(text, (width / 2).toFloat(), 200f, textPaint)

        return bitmap
    }
}
