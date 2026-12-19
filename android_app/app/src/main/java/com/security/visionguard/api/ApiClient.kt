package com.security.visionguard.api

import android.content.Context
import com.security.visionguard.util.AppPreferences
import okhttp3.OkHttpClient
import okhttp3.logging.HttpLoggingInterceptor
import retrofit2.Retrofit
import retrofit2.converter.gson.GsonConverterFactory
import java.util.concurrent.TimeUnit

object ApiClient {

    private var currentBaseUrl: String? = null
    private var cachedService: AlertApiService? = null
    private var cachedOkHttpClient: OkHttpClient? = null
    private var appContext: Context? = null

    fun init(context: Context) {
        appContext = context.applicationContext
    }

    fun getOkHttpClient(): OkHttpClient {
        if (cachedOkHttpClient == null) {
            val logging = HttpLoggingInterceptor().apply {
                level = HttpLoggingInterceptor.Level.BASIC
            }

            cachedOkHttpClient = OkHttpClient.Builder()
                .connectTimeout(8, TimeUnit.SECONDS)
                .readTimeout(15, TimeUnit.SECONDS)
                .writeTimeout(15, TimeUnit.SECONDS)
                .addInterceptor { chain ->
                    val builder = chain.request().newBuilder()
                        .addHeader("Bypass-Tunnel-Reminder", "true")
                    appContext?.let { ctx ->
                        val key = AppPreferences(ctx).accessKey
                        if (key.isNotBlank()) {
                            builder.addHeader("X-Access-Key", key)
                        }
                    }
                    chain.proceed(builder.build())
                }
                .addInterceptor(logging)
                .build()
        }
        return cachedOkHttpClient!!
    }

    fun getService(context: Context): AlertApiService {
        init(context)
        val prefs = AppPreferences(context)
        var serverUrl = prefs.serverUrl.trim()
        if (!serverUrl.endsWith("/")) {
            serverUrl += "/"
        }

        if (cachedService != null && currentBaseUrl == serverUrl) {
            return cachedService!!
        }

        val retrofit = Retrofit.Builder()
            .baseUrl(serverUrl)
            .client(getOkHttpClient())
            .addConverterFactory(GsonConverterFactory.create())
            .build()

        currentBaseUrl = serverUrl
        cachedService = retrofit.create(AlertApiService::class.java)
        return cachedService!!
    }

    /**
     * Resolves local or relative snapshot URLs so they can be accessed from the Android device.
     * Guarantees routing through the currently configured PC/Server host, or uses direct Cloud/Firebase CDN.
     */
    fun resolveSnapshotUrl(rawUrl: String, context: Context): String {
        if (rawUrl.isBlank()) return ""

        // 1. Direct Firebase Cloud Storage / External Worldwide CDN URLs:
        // Use directly without modifying - works anywhere on Earth regardless of network!
        if (rawUrl.startsWith("https://firebasestorage.googleapis.com") ||
            rawUrl.startsWith("https://storage.googleapis.com") ||
            (rawUrl.startsWith("https://") && !rawUrl.contains("192.168.") && !rawUrl.contains("localhost") && !rawUrl.contains("127.0.0.1"))) {
            return rawUrl
        }

        val prefs = AppPreferences(context)
        val serverBase = prefs.serverUrl.trimEnd('/')

        // 2. Relative or local /uploads/ snapshots -> route to configured server base (Local IP or Universal Tunnel)
        val uploadsIdx = rawUrl.indexOf("/uploads/")
        if (uploadsIdx != -1) {
            return "$serverBase${rawUrl.substring(uploadsIdx)}"
        }

        // Relative path
        if (rawUrl.startsWith("/")) {
            return "$serverBase$rawUrl"
        }

        // 3. If server returned localhost or 127.0.0.1, replace with configured server base host
        if (rawUrl.contains("localhost") || rawUrl.contains("127.0.0.1")) {
            val pathPart = rawUrl.substringAfter(":5000", "")
            if (pathPart.isNotEmpty()) {
                return "$serverBase$pathPart"
            }
        }

        return rawUrl
    }
}
