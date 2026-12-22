package com.security.visionguard.ui

import android.Manifest
import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.content.pm.PackageManager
import android.content.res.ColorStateList
import android.os.Build
import android.os.Bundle
import android.view.LayoutInflater
import android.view.View
import android.widget.LinearLayout
import android.widget.RadioButton
import android.widget.RadioGroup
import android.widget.TextView
import android.widget.Toast
import androidx.activity.result.contract.ActivityResultContracts
import androidx.appcompat.app.AlertDialog
import androidx.appcompat.app.AppCompatActivity
import androidx.core.content.ContextCompat
import androidx.lifecycle.lifecycleScope
import androidx.recyclerview.widget.LinearLayoutManager
import com.google.android.material.button.MaterialButton
import com.google.android.material.materialswitch.MaterialSwitch
import com.google.android.material.textfield.TextInputEditText
import com.security.visionguard.R
import com.security.visionguard.VisionGuardApp
import com.security.visionguard.api.ApiClient
import com.security.visionguard.api.DeviceConfig
import com.security.visionguard.api.LogoutRequest
import com.security.visionguard.databinding.ActivityMainBinding
import com.security.visionguard.model.AlertItem
import com.security.visionguard.service.AlertNotificationHelper
import com.security.visionguard.service.ServerMonitorService
import com.security.visionguard.util.AppPreferences
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.delay
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext

class MainActivity : AppCompatActivity() {

    private lateinit var binding: ActivityMainBinding
    private lateinit var adapter: AlertAdapter
    private lateinit var prefs: AppPreferences

    private var allAlerts: MutableList<AlertItem> = mutableListOf()
    private var currentFilter: String = "ALL"

    // Android 13+ Notification Permission
    private val requestNotificationPermission =
        registerForActivityResult(ActivityResultContracts.RequestPermission()) { isGranted ->
            if (isGranted) {
                Toast.makeText(this, "✅ Notifications enabled! New entries will drop alerts.", Toast.LENGTH_SHORT).show()
            } else {
                Toast.makeText(this, "⚠️ Notification permission denied. Alerts cannot pop up.", Toast.LENGTH_LONG).show()
            }
        }

    // Broadcast receiver for live alerts & server connection status
    private val alertReceiver = object : BroadcastReceiver() {
        override fun onReceive(context: Context?, intent: Intent?) {
            when (intent?.action) {
                VisionGuardApp.ACTION_NEW_ALERT -> {
                    @Suppress("DEPRECATION")
                    val newAlert = intent.getSerializableExtra(VisionGuardApp.EXTRA_ALERT_ITEM) as? AlertItem
                    if (newAlert != null) {
                        onLiveAlertReceived(newAlert)
                    }
                }
                ServerMonitorService.ACTION_CONNECTION_STATUS -> {
                    val status = intent.getStringExtra(ServerMonitorService.EXTRA_STATUS) ?: "DISCONNECTED"
                    updateStatusUi(status)
                }
            }
        }
    }

    private var livePollingJob: Job? = null

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        prefs = AppPreferences(this)
        if (!prefs.isAuthorized || prefs.accessKey.isBlank()) {
            startActivity(Intent(this, AccessKeyActivity::class.java))
            finish()
            return
        }

        binding = ActivityMainBinding.inflate(layoutInflater)
        setContentView(binding.root)

        setupViews()
        setupFilterChips()
        checkNotificationPermission()
        registerReceivers()
        startServerMonitorService()
        loadAlerts()
    }

    override fun onResume() {
        super.onResume()
        if (!prefs.isAuthorized || prefs.accessKey.isBlank()) {
            startActivity(Intent(this, AccessKeyActivity::class.java))
            finish()
            return
        }
        startServerMonitorService()
        startLivePolling()
        loadAlerts()
    }

    override fun onPause() {
        super.onPause()
        stopLivePolling()
    }

    override fun onDestroy() {
        super.onDestroy()
        stopLivePolling()
        try {
            unregisterReceiver(alertReceiver)
        } catch (e: Exception) {
            // Already unregistered
        }
    }

    private fun startLivePolling() {
        livePollingJob?.cancel()
        livePollingJob = lifecycleScope.launch(Dispatchers.IO) {
            while (isActive) {
                delay(2500)
                try {
                    val service = ApiClient.getService(this@MainActivity)
                    val response = service.getAlerts(limit = 10)
                    if (response.success && response.alerts.isNotEmpty()) {
                        val latest = response.alerts.first()
                        val lastNotified = prefs.lastNotifiedAlertId
                        if (lastNotified > 0 && latest.id > lastNotified) {
                            prefs.lastNotifiedAlertId = latest.id
                            AlertNotificationHelper.showNotification(this@MainActivity, latest)
                            withContext(Dispatchers.Main) {
                                onLiveAlertReceived(latest)
                                updateStatusUi("CONNECTED")
                            }
                        } else if (lastNotified == 0L) {
                            prefs.lastNotifiedAlertId = latest.id
                        }
                    }
                } catch (e: retrofit2.HttpException) {
                withContext(Dispatchers.Main) {
                    binding.swipeRefreshLayout.isRefreshing = false
                    if (e.code() == 401) {
                        lockAndRedirectToKeyScreen("Access key revoked or invalid. Please re-enter key.")
                    } else {
                        updateStatusUi("DISCONNECTED")
                    }
                }
            } catch (e: Exception) {
                    // Ignore transient network errors
                }
            }
        }
    }

    private fun stopLivePolling() {
        livePollingJob?.cancel()
        livePollingJob = null
    }

    private fun setupViews() {
        adapter = AlertAdapter(
            onItemClick = { alertItem ->
                val intent = Intent(this, AlertDetailActivity::class.java).apply {
                    putExtra(VisionGuardApp.EXTRA_ALERT_ITEM, alertItem)
                }
                startActivity(intent)
            },
            onItemLongClick = { alertItem ->
                if (prefs.userRole == "admin") {
                    confirmDeleteSingleAlert(alertItem)
                }
            }
        )

        binding.rvAlerts.layoutManager = LinearLayoutManager(this)
        binding.rvAlerts.adapter = adapter

        binding.swipeRefreshLayout.setOnRefreshListener {
            loadAlerts()
        }

        binding.btnRefresh.setOnClickListener {
            loadAlerts()
        }

        binding.btnSettings.setOnClickListener {
            showServerSettingsDialog()
        }

        binding.btnCameraMode.visibility = if (prefs.userRole == "admin") View.VISIBLE else View.GONE
        binding.btnCameraMode.setOnClickListener {
            showCameraModeDialog()
        }

        // Test Notification Button: Immediately drops test alert with image!
        binding.btnTestNotification.setOnClickListener {
            lifecycleScope.launch {
                AlertNotificationHelper.showTestNotification(this@MainActivity)
                Toast.makeText(this@MainActivity, "🔔 Dropped Test Notification! Pull down shade to view.", Toast.LENGTH_SHORT).show()
            }
        }
    }

    private fun setupFilterChips() {
        binding.chipGroupFilter.setOnCheckedStateChangeListener { _, checkedIds ->
            currentFilter = when {
                checkedIds.contains(R.id.chipHuman) -> "HUMAN"
                checkedIds.contains(R.id.chipDog) -> "DOG"
                checkedIds.contains(R.id.chipTiger) -> "TIGER"
                checkedIds.contains(R.id.chipBear) -> "BEAR"
                else -> "ALL"
            }
            applyFilter()
        }
    }

    private fun applyFilter() {
        val filtered = if (currentFilter == "ALL") {
            allAlerts
        } else {
            allAlerts.filter { it.label.uppercase().contains(currentFilter) }
        }

        adapter.submitList(filtered.toList())
        binding.layoutEmptyState.visibility = if (filtered.isEmpty()) View.VISIBLE else View.GONE
        binding.rvAlerts.visibility = if (filtered.isEmpty()) View.GONE else View.VISIBLE
    }

    private fun onLiveAlertReceived(newAlert: AlertItem) {
        // Prevent duplicates
        if (allAlerts.none { it.id == newAlert.id }) {
            allAlerts.add(0, newAlert)
            applyFilter()
            binding.rvAlerts.scrollToPosition(0)
            Toast.makeText(this, "🚨 New Entry: ${newAlert.label} (${newAlert.getFormattedConfidence()})", Toast.LENGTH_SHORT).show()
        }
    }

    private fun checkNotificationPermission() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            if (ContextCompat.checkSelfPermission(
                    this,
                    Manifest.permission.POST_NOTIFICATIONS
                ) != PackageManager.PERMISSION_GRANTED
            ) {
                requestNotificationPermission.launch(Manifest.permission.POST_NOTIFICATIONS)
            }
        }
    }

    private fun registerReceivers() {
        val filter = IntentFilter().apply {
            addAction(VisionGuardApp.ACTION_NEW_ALERT)
            addAction(ServerMonitorService.ACTION_CONNECTION_STATUS)
        }
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            registerReceiver(alertReceiver, filter, Context.RECEIVER_NOT_EXPORTED)
        } else {
            registerReceiver(alertReceiver, filter)
        }
    }

    private fun startServerMonitorService() {
        if (prefs.isLiveMonitorEnabled) {
            try {
                val serviceIntent = Intent(this, ServerMonitorService::class.java)
                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
                    startForegroundService(serviceIntent)
                } else {
                    startService(serviceIntent)
                }
            } catch (e: Exception) {
                // Ignore service start exception
            }
        }
    }

    private fun updateStatusUi(status: String) {
        when (status) {
            "CONNECTED" -> {
                binding.viewStatusDot.backgroundTintList = ColorStateList.valueOf(
                    ContextCompat.getColor(this, R.color.status_connected)
                )
                binding.tvStatusSub.text = "Connected (${prefs.serverUrl})"
                binding.tvStatusSub.setTextColor(ContextCompat.getColor(this, R.color.status_connected))
            }
            "CONNECTING" -> {
                binding.viewStatusDot.backgroundTintList = ColorStateList.valueOf(
                    ContextCompat.getColor(this, R.color.status_connecting)
                )
                binding.tvStatusSub.text = "Connecting to ${prefs.serverUrl}..."
                binding.tvStatusSub.setTextColor(ContextCompat.getColor(this, R.color.status_connecting))
            }
            else -> {
                binding.viewStatusDot.backgroundTintList = ColorStateList.valueOf(
                    ContextCompat.getColor(this, R.color.status_disconnected)
                )
                binding.tvStatusSub.text = "Offline / Server Disconnected"
                binding.tvStatusSub.setTextColor(ContextCompat.getColor(this, R.color.status_disconnected))
            }
        }
    }

    private fun lockAndRedirectToKeyScreen(reason: String? = null) {
        val oldKey = prefs.accessKey
        val oldToken = prefs.fcmToken
        prefs.clearAuth()
        stopService(Intent(this, ServerMonitorService::class.java))
        lifecycleScope.launch(Dispatchers.IO) {
            try {
                if (oldKey.isNotBlank() || oldToken.isNotBlank()) {
                    ApiClient.getService(this@MainActivity).logoutDevice(
                        LogoutRequest(access_key = oldKey, fcm_token = oldToken)
                    )
                }
            } catch (_: Exception) {
            }
        }
        if (!reason.isNullOrBlank()) {
            Toast.makeText(this, reason, Toast.LENGTH_LONG).show()
        }
        startActivity(Intent(this, AccessKeyActivity::class.java))
        finish()
    }

    private fun loadAlerts() {
        binding.swipeRefreshLayout.isRefreshing = true

        lifecycleScope.launch(Dispatchers.IO) {
            try {
                val service = ApiClient.getService(this@MainActivity)
                val response = service.getAlerts(limit = 50)

                withContext(Dispatchers.Main) {
                    binding.swipeRefreshLayout.isRefreshing = false
                    if (response.success && response.alerts.isNotEmpty()) {
                        allAlerts.clear()
                        allAlerts.addAll(response.alerts)
                        applyFilter()
                        updateStatusUi("CONNECTED")
                    } else {
                        allAlerts.clear()
                        applyFilter()
                    }
                }
            } catch (e: retrofit2.HttpException) {
                withContext(Dispatchers.Main) {
                    binding.swipeRefreshLayout.isRefreshing = false
                    if (e.code() == 401) {
                        lockAndRedirectToKeyScreen("Access key revoked or invalid. Please re-enter key.")
                    } else {
                        updateStatusUi("DISCONNECTED")
                    }
                }
            } catch (e: Exception) {
                withContext(Dispatchers.Main) {
                    binding.swipeRefreshLayout.isRefreshing = false
                    updateStatusUi("DISCONNECTED")
                }
            }
        }
    }

    private fun showCameraModeDialog() {
        if (prefs.userRole != "admin") {
            Toast.makeText(this, "Admin access key required for ESP32 settings.", Toast.LENGTH_SHORT).show()
            return
        }
        val view = LayoutInflater.from(this).inflate(R.layout.dialog_camera_mode, null)
        val rgSwitchMode = view.findViewById<RadioGroup>(R.id.rgSwitchMode)
        val rbModeManual = view.findViewById<RadioButton>(R.id.rbModeManual)
        val rbModeLdr = view.findViewById<RadioButton>(R.id.rbModeLdr)
        val rbModeSchedule = view.findViewById<RadioButton>(R.id.rbModeSchedule)

        val layoutManual = view.findViewById<LinearLayout>(R.id.layoutManualOptions)
        val layoutLdr = view.findViewById<LinearLayout>(R.id.layoutLdrOptions)
        val layoutSchedule = view.findViewById<LinearLayout>(R.id.layoutScheduleOptions)

        val rbManualDay = view.findViewById<RadioButton>(R.id.rbManualDay)
        val rbManualNight = view.findViewById<RadioButton>(R.id.rbManualNight)
        val switchLdrDarkHigh = view.findViewById<MaterialSwitch>(R.id.switchLdrDarkHigh)
        val etLdrSamples = view.findViewById<TextInputEditText>(R.id.etLdrSamples)
        val etLdrThreshold = view.findViewById<TextInputEditText>(R.id.etLdrThreshold)
        val tvServerTimeInfo = view.findViewById<TextView>(R.id.tvServerTimeInfo)
        val etNightStart = view.findViewById<TextInputEditText>(R.id.etNightStart)
        val etNightEnd = view.findViewById<TextInputEditText>(R.id.etNightEnd)
        val etNightCamIp = view.findViewById<TextInputEditText>(R.id.etDialogNightCamIp)
        val etThreshold = view.findViewById<TextInputEditText>(R.id.etDialogThreshold)
        val etWifiSsid = view.findViewById<TextInputEditText>(R.id.etDialogWifiSsid)
        val etWifiPass = view.findViewById<TextInputEditText>(R.id.etDialogWifiPass)

        fun updateSubPanels(checkedId: Int) {
            layoutManual.visibility = if (checkedId == R.id.rbModeManual) View.VISIBLE else View.GONE
            layoutLdr.visibility = if (checkedId == R.id.rbModeLdr) View.VISIBLE else View.GONE
            layoutSchedule.visibility = if (checkedId == R.id.rbModeSchedule) View.VISIBLE else View.GONE
        }

        rgSwitchMode.setOnCheckedChangeListener { _, checkedId ->
            updateSubPanels(checkedId)
        }

        rbModeManual.isChecked = true
        rbManualDay.isChecked = true
        updateSubPanels(R.id.rbModeManual)

        // Fetch current config + server time from backend
        lifecycleScope.launch(Dispatchers.IO) {
            try {
                val resp = ApiClient.getService(this@MainActivity).getDeviceConfig("Unit 1")
                val cfg = resp.config
                if (resp.success && cfg != null) {
                    withContext(Dispatchers.Main) {
                        when (cfg.switch_mode) {
                            "ldr" -> rbModeLdr.isChecked = true
                            "schedule" -> rbModeSchedule.isChecked = true
                            else -> rbModeManual.isChecked = true
                        }
                        if (cfg.manual_vision == "night") rbManualNight.isChecked = true else rbManualDay.isChecked = true
                        switchLdrDarkHigh.isChecked = cfg.ldr_dark_high
                        etLdrSamples.setText(cfg.ldr_samples.toString())
                        etLdrThreshold.setText(cfg.ldr_threshold.toString())
                        etNightStart.setText(cfg.night_start)
                        etNightEnd.setText(cfg.night_end)
                        etNightCamIp.setText(cfg.night_cam_ip)
                        etThreshold.setText(cfg.threshold.toString())
                        if (cfg.wifi_ssid.isNotBlank()) etWifiSsid.setText(cfg.wifi_ssid)
                        if (!cfg.server_time_hhmm.isNullOrBlank()) {
                            tvServerTimeInfo.text = "Time Schedule (Server Time: ${cfg.server_time_hhmm})"
                        }
                    }
                }
            } catch (_: Exception) {
            }
        }

        AlertDialog.Builder(this)
            .setView(view)
            .setPositiveButton("Apply to ESP32") { _, _ ->
                val mode = when (rgSwitchMode.checkedRadioButtonId) {
                    R.id.rbModeLdr -> "ldr"
                    R.id.rbModeSchedule -> "schedule"
                    else -> "manual"
                }
                val manualVis = if (rbManualNight.isChecked) "night" else "day"
                val nightStart = etNightStart.text?.toString()?.trim()?.ifBlank { "18:30" } ?: "18:30"
                val nightEnd = etNightEnd.text?.toString()?.trim()?.ifBlank { "06:00" } ?: "06:00"
                val nightIp = etNightCamIp.text?.toString()?.trim()?.ifBlank { "192.168.4.2" } ?: "192.168.4.2"
                val thresh = (etThreshold.text?.toString()?.toIntOrNull() ?: 40).coerceIn(20, 90)
                val ldrSamples = (etLdrSamples.text?.toString()?.toIntOrNull() ?: 50).coerceIn(5, 200)
                val ldrThreshold = (etLdrThreshold.text?.toString()?.toIntOrNull() ?: 2000).coerceIn(100, 4000)
                val wifiSsid = etWifiSsid.text?.toString()?.trim() ?: ""
                val wifiPass = etWifiPass.text?.toString()?.trim() ?: ""

                val newCfg = DeviceConfig(
                    device_id = "Unit 1",
                    switch_mode = mode,
                    manual_vision = manualVis,
                    night_start = nightStart,
                    night_end = nightEnd,
                    ldr_dark_high = switchLdrDarkHigh.isChecked,
                    ldr_samples = ldrSamples,
                    ldr_threshold = ldrThreshold,
                    night_cam_ip = nightIp,
                    threshold = thresh,
                    wifi_ssid = wifiSsid,
                    wifi_password = wifiPass
                )

                lifecycleScope.launch(Dispatchers.IO) {
                    try {
                        val res = ApiClient.getService(this@MainActivity).updateDeviceConfig(newCfg)
                        withContext(Dispatchers.Main) {
                            if (res.success) {
                                Toast.makeText(
                                    this@MainActivity,
                                    "Saved ESP32 Mode: ${mode.uppercase()}",
                                    Toast.LENGTH_SHORT
                                ).show()
                            } else {
                                Toast.makeText(this@MainActivity, "Failed to save config", Toast.LENGTH_SHORT).show()
                            }
                        }
                    } catch (e: retrofit2.HttpException) {
                        withContext(Dispatchers.Main) {
                            if (e.code() == 401) {
                                lockAndRedirectToKeyScreen("Access key revoked or invalid.")
                            } else if (e.code() == 403) {
                                Toast.makeText(this@MainActivity, "Admin key required to change ESP32 settings.", Toast.LENGTH_LONG).show()
                            } else {
                                Toast.makeText(this@MainActivity, "Error: ${e.code()}", Toast.LENGTH_SHORT).show()
                            }
                        }
                    } catch (_: Exception) {
                        withContext(Dispatchers.Main) {
                            Toast.makeText(this@MainActivity, "Server unreachable", Toast.LENGTH_SHORT).show()
                        }
                    }
                }
            }
            .setNegativeButton(R.string.cancel, null)
            .show()
    }

    private fun showServerSettingsDialog() {
        val view = LayoutInflater.from(this).inflate(R.layout.dialog_server_settings, null)
        val etServerUrl = view.findViewById<TextInputEditText>(R.id.etServerUrl)
        val btnPresetEmulator = view.findViewById<MaterialButton>(R.id.btnPresetEmulator)
        val btnPresetLocal = view.findViewById<MaterialButton>(R.id.btnPresetLocal)
        val switchLiveMonitor = view.findViewById<MaterialSwitch>(R.id.switchLiveMonitor)

        etServerUrl.setText(prefs.serverUrl)
        switchLiveMonitor.isChecked = prefs.isLiveMonitorEnabled

        btnPresetEmulator.setOnClickListener {
            etServerUrl.setText("http://10.0.2.2:5000")
        }

        btnPresetLocal.setOnClickListener {
            etServerUrl.setText("http://127.0.0.1:5000")
        }

        val dialogBuilder = AlertDialog.Builder(this)
            .setView(view)
            .setPositiveButton(R.string.save) { _, _ ->
                val newUrl = etServerUrl.text?.toString()?.trim() ?: ""
                if (newUrl.isNotBlank()) {
                    prefs.serverUrl = newUrl
                    prefs.isLiveMonitorEnabled = switchLiveMonitor.isChecked

                    Toast.makeText(this, "Saved server: $newUrl", Toast.LENGTH_SHORT).show()

                    // Restart monitor service with new URL
                    stopService(Intent(this, ServerMonitorService::class.java))
                    if (prefs.isLiveMonitorEnabled) {
                        startServerMonitorService()
                    }
                    loadAlerts()
                }
            }
            .setNeutralButton("Lock / Switch Key") { _, _ ->
                lockAndRedirectToKeyScreen("App locked. Enter an access key to unlock.")
            }
            .setNegativeButton(R.string.cancel, null)

        if (prefs.userRole == "admin") {
            dialogBuilder.setTitle("Server Settings (Admin)")
            // Also allow clearing all server alerts from settings via long-press or button
        }
        dialogBuilder.show()
    }

    private fun confirmDeleteSingleAlert(alertItem: AlertItem) {
        AlertDialog.Builder(this)
            .setTitle("Delete Alert")
            .setMessage("Delete ${alertItem.label} alert and snapshot image from server?\n\nTip: You can also clear ALL alerts from the server.")
            .setPositiveButton("Delete This") { _, _ ->
                lifecycleScope.launch(Dispatchers.IO) {
                    try {
                        ApiClient.getApiService(this@MainActivity).deleteAlert(alertItem.id)
                        withContext(Dispatchers.Main) {
                            allAlerts.removeAll { it.id == alertItem.id }
                            applyFilter()
                            Toast.makeText(this@MainActivity, "Alert deleted from server.", Toast.LENGTH_SHORT).show()
                        }
                    } catch (e: Exception) {
                        withContext(Dispatchers.Main) {
                            Toast.makeText(this@MainActivity, "Delete failed: ${e.message}", Toast.LENGTH_SHORT).show()
                        }
                    }
                }
            }
            .setNeutralButton("Clear All Alerts") { _, _ ->
                lifecycleScope.launch(Dispatchers.IO) {
                    try {
                        ApiClient.getApiService(this@MainActivity).clearAllAlerts(true)
                        withContext(Dispatchers.Main) {
                            allAlerts.clear()
                            applyFilter()
                            Toast.makeText(this@MainActivity, "All server alerts cleared.", Toast.LENGTH_SHORT).show()
                        }
                    } catch (e: Exception) {
                        withContext(Dispatchers.Main) {
                            Toast.makeText(this@MainActivity, "Clear failed: ${e.message}", Toast.LENGTH_SHORT).show()
                        }
                    }
                }
            }
            .setNegativeButton(R.string.cancel, null)
            .show()
    }
}
