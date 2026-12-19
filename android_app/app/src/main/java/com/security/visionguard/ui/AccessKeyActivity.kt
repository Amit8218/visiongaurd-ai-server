package com.security.visionguard.ui

import android.content.Intent
import android.os.Build
import android.os.Bundle
import android.view.View
import android.widget.ProgressBar
import android.widget.TextView
import android.widget.Toast
import androidx.appcompat.app.AppCompatActivity
import androidx.lifecycle.lifecycleScope
import com.google.android.material.button.MaterialButton
import com.google.android.material.textfield.TextInputEditText
import com.google.firebase.messaging.FirebaseMessaging
import com.security.visionguard.R
import com.security.visionguard.api.ApiClient
import com.security.visionguard.api.VerifyKeyRequest
import com.security.visionguard.util.AppPreferences
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import kotlinx.coroutines.tasks.await
import kotlinx.coroutines.withContext
import retrofit2.HttpException

class AccessKeyActivity : AppCompatActivity() {

    private lateinit var prefs: AppPreferences
    private lateinit var etAccessKey: TextInputEditText
    private lateinit var etServerUrl: TextInputEditText
    private lateinit var tvAuthError: TextView
    private lateinit var btnVerifyKey: MaterialButton
    private lateinit var progressAuth: ProgressBar

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        prefs = AppPreferences(this)

        if (prefs.isAuthorized && prefs.accessKey.isNotBlank()) {
            navigateToMain()
            return
        }

        setContentView(R.layout.activity_access_key)

        etAccessKey = findViewById(R.id.etAccessKey)
        etServerUrl = findViewById(R.id.etAuthServerUrl)
        tvAuthError = findViewById(R.id.tvAuthError)
        btnVerifyKey = findViewById(R.id.btnVerifyKey)
        progressAuth = findViewById(R.id.progressAuth)

        etServerUrl.setText(prefs.serverUrl)

        btnVerifyKey.setOnClickListener {
            verifyAndUnlock()
        }
    }

    private fun verifyAndUnlock() {
        val key = etAccessKey.text?.toString()?.trim() ?: ""
        val serverUrl = etServerUrl.text?.toString()?.trim() ?: ""

        if (key.isEmpty()) {
            showError("Please enter your access key.")
            return
        }
        if (serverUrl.isNotEmpty()) {
            prefs.serverUrl = serverUrl
        }

        setLoading(true)
        tvAuthError.visibility = View.GONE

        lifecycleScope.launch {
            val token = withContext(Dispatchers.IO) {
                fetchFcmTokenSafe()
            }
            if (token.isNotBlank()) {
                prefs.fcmToken = token
            }

            try {
                val resp = withContext(Dispatchers.IO) {
                    val service = ApiClient.getService(this@AccessKeyActivity)
                    service.verifyAccessKey(
                        VerifyKeyRequest(
                            access_key = key,
                            fcm_token = token,
                            device_name = "${Build.MANUFACTURER} ${Build.MODEL}".trim()
                        )
                    )
                }

                if (resp.success && resp.authorized) {
                    prefs.accessKey = key
                    prefs.userLabel = resp.label.ifBlank { "Authorized User" }
                    prefs.userRole = resp.role.ifBlank { "user" }
                    prefs.isAuthorized = true
                    Toast.makeText(
                        this@AccessKeyActivity,
                        "Welcome, ${prefs.userLabel}!",
                        Toast.LENGTH_SHORT
                    ).show()
                    navigateToMain()
                } else {
                    setLoading(false)
                    showError(resp.error ?: "Invalid or revoked access key.")
                }
            } catch (e: HttpException) {
                setLoading(false)
                if (e.code() == 401) {
                    showError("Invalid or revoked access key.")
                } else {
                    showError("Server error (${e.code()}). Check server URL.")
                }
            } catch (e: Exception) {
                setLoading(false)
                showError("Cannot reach server at ${prefs.serverUrl}. Check Wi-Fi and server status.")
            }
        }
    }

    private suspend fun fetchFcmTokenSafe(): String {
        return try {
            FirebaseMessaging.getInstance().token.await()
        } catch (e: Exception) {
            prefs.fcmToken
        }
    }

    private fun setLoading(loading: Boolean) {
        btnVerifyKey.isEnabled = !loading
        progressAuth.visibility = if (loading) View.VISIBLE else View.GONE
    }

    private fun showError(msg: String) {
        tvAuthError.text = msg
        tvAuthError.visibility = View.VISIBLE
    }

    private fun navigateToMain() {
        startActivity(Intent(this, MainActivity::class.java))
        finish()
    }
}
