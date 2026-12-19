package com.security.visionguard.util

import android.content.Context
import android.content.SharedPreferences

class AppPreferences(context: Context) {

    private val prefs: SharedPreferences = context.getSharedPreferences(PREF_NAME, Context.MODE_PRIVATE)

    companion object {
        private const val PREF_NAME = "visionguard_settings"
        private const val KEY_SERVER_URL = "key_server_url"
        private const val KEY_LIVE_MONITOR = "key_live_monitor"
        private const val KEY_LAST_NOTIFIED_ID = "key_last_notified_id"
        private const val KEY_ACCESS_KEY = "key_access_key"
        private const val KEY_IS_AUTHORIZED = "key_is_authorized"
        private const val KEY_USER_LABEL = "key_user_label"
        private const val KEY_USER_ROLE = "key_user_role"
        private const val KEY_FCM_TOKEN = "key_fcm_token"
        const val DEFAULT_SERVER_URL = "https://visiongaurd-ai-server.onrender.com"
    }

    var serverUrl: String
        get() {
            val saved = prefs.getString(KEY_SERVER_URL, DEFAULT_SERVER_URL) ?: DEFAULT_SERVER_URL
            // If saved URL points to obsolete local IP or failed tunnel, auto-upgrade to permanent Render URL
            if (saved.contains("loca.lt") || saved.contains("ngrok") || saved.contains("192.168.31.29") || saved.contains("192.168.31.31")) {
                return DEFAULT_SERVER_URL
            }
            return saved
        }
        set(value) {
            val clean = if (value.endsWith("/")) value.dropLast(1) else value
            prefs.edit().putString(KEY_SERVER_URL, clean).apply()
        }

    var isLiveMonitorEnabled: Boolean
        get() = prefs.getBoolean(KEY_LIVE_MONITOR, true)
        set(value) = prefs.edit().putBoolean(KEY_LIVE_MONITOR, value).apply()

    var lastNotifiedAlertId: Long
        get() = prefs.getLong(KEY_LAST_NOTIFIED_ID, 0L)
        set(value) = prefs.edit().putLong(KEY_LAST_NOTIFIED_ID, value).apply()

    var accessKey: String
        get() = prefs.getString(KEY_ACCESS_KEY, "") ?: ""
        set(value) = prefs.edit().putString(KEY_ACCESS_KEY, value.trim()).apply()

    var isAuthorized: Boolean
        get() = prefs.getBoolean(KEY_IS_AUTHORIZED, false)
        set(value) = prefs.edit().putBoolean(KEY_IS_AUTHORIZED, value).apply()

    var userLabel: String
        get() = prefs.getString(KEY_USER_LABEL, "") ?: ""
        set(value) = prefs.edit().putString(KEY_USER_LABEL, value).apply()

    var userRole: String
        get() = prefs.getString(KEY_USER_ROLE, "user") ?: "user"
        set(value) = prefs.edit().putString(KEY_USER_ROLE, value).apply()

    var fcmToken: String
        get() = prefs.getString(KEY_FCM_TOKEN, "") ?: ""
        set(value) = prefs.edit().putString(KEY_FCM_TOKEN, value).apply()

    fun clearAuth() {
        prefs.edit()
            .remove(KEY_ACCESS_KEY)
            .remove(KEY_USER_LABEL)
            .remove(KEY_USER_ROLE)
            .putBoolean(KEY_IS_AUTHORIZED, false)
            .apply()
    }
}
