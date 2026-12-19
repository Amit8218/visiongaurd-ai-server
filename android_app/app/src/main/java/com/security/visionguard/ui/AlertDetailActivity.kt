package com.security.visionguard.ui

import android.content.res.ColorStateList
import android.graphics.Color
import android.os.Bundle
import android.view.MenuItem
import androidx.appcompat.app.AppCompatActivity
import androidx.core.content.ContextCompat
import com.bumptech.glide.Glide
import com.bumptech.glide.load.resource.drawable.DrawableTransitionOptions
import com.security.visionguard.R
import com.security.visionguard.VisionGuardApp
import com.security.visionguard.api.ApiClient
import com.security.visionguard.databinding.ActivityAlertDetailBinding
import com.security.visionguard.model.AlertItem

class AlertDetailActivity : AppCompatActivity() {

    private lateinit var binding: ActivityAlertDetailBinding

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        binding = ActivityAlertDetailBinding.inflate(layoutInflater)
        setContentView(binding.root)

        setupToolbar()
        populateData()
    }

    private fun setupToolbar() {
        setSupportActionBar(binding.toolbarDetail)
        supportActionBar?.setDisplayHomeAsUpEnabled(true)
        supportActionBar?.setDisplayShowHomeEnabled(true)
        binding.toolbarDetail.setNavigationOnClickListener {
            finish()
        }
    }

    private fun populateData() {
        @Suppress("DEPRECATION")
        val alertItem = intent.getSerializableExtra(VisionGuardApp.EXTRA_ALERT_ITEM) as? AlertItem ?: return

        val upperLabel = alertItem.label.uppercase()
        binding.tvDetailLabel.text = upperLabel

        val badgeColor = when {
            upperLabel.contains("HUMAN") -> ContextCompat.getColor(this, R.color.color_human)
            upperLabel.contains("DOG") -> ContextCompat.getColor(this, R.color.color_dog)
            upperLabel.contains("TIGER") -> ContextCompat.getColor(this, R.color.color_tiger)
            upperLabel.contains("BEAR") -> ContextCompat.getColor(this, R.color.color_bear)
            else -> Color.parseColor("#38BDF8")
        }
        binding.tvDetailLabel.backgroundTintList = ColorStateList.valueOf(badgeColor)

        binding.tvDetailConfidence.text = alertItem.getFormattedConfidence()
        binding.tvDetailDeviceId.text = alertItem.device_id

        val isNight = alertItem.vision_mode.uppercase().contains("NIGHT")
        binding.tvDetailVisionMode.text = if (isNight) "Night Vision (NoIR / IR)" else "Day Vision (RGB)"

        binding.tvDetailTimestamp.text = if (alertItem.created_at.isNotBlank()) alertItem.created_at else "Live Real-Time"

        val resolvedUrl = ApiClient.resolveSnapshotUrl(alertItem.snapshot_url, this)
        binding.tvDetailUrl.text = if (resolvedUrl.isNotBlank()) resolvedUrl else "On-Device Storage"

        if (resolvedUrl.isNotBlank()) {
            Glide.with(this)
                .load(resolvedUrl)
                .transition(DrawableTransitionOptions.withCrossFade())
                .placeholder(R.drawable.badge_background)
                .error(R.drawable.ic_notification)
                .into(binding.ivDetailSnapshot)
        }
    }

    override fun onOptionsItemSelected(item: MenuItem): Boolean {
        if (item.itemId == android.R.id.home) {
            finish()
            return true
        }
        return super.onOptionsItemSelected(item)
    }
}
