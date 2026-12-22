package com.security.visionguard.ui

import android.content.res.ColorStateList
import android.graphics.Color
import android.view.LayoutInflater
import android.view.ViewGroup
import androidx.core.content.ContextCompat
import androidx.recyclerview.widget.DiffUtil
import androidx.recyclerview.widget.ListAdapter
import androidx.recyclerview.widget.RecyclerView
import com.bumptech.glide.Glide
import com.bumptech.glide.load.resource.drawable.DrawableTransitionOptions
import com.security.visionguard.R
import com.security.visionguard.api.ApiClient
import com.security.visionguard.databinding.ItemAlertCardBinding
import com.security.visionguard.model.AlertItem

class AlertAdapter(
    private val onItemClick: (AlertItem) -> Unit,
    private val onItemLongClick: ((AlertItem) -> Unit)? = null
) : ListAdapter<AlertItem, AlertAdapter.AlertViewHolder>(AlertDiffCallback()) {

    override fun onCreateViewHolder(parent: ViewGroup, viewType: Int): AlertViewHolder {
        val binding = ItemAlertCardBinding.inflate(
            LayoutInflater.from(parent.context),
            parent,
            false
        )
        return AlertViewHolder(binding)
    }

    override fun onBindViewHolder(holder: AlertViewHolder, position: Int) {
        holder.bind(getItem(position))
    }

    inner class AlertViewHolder(
        private val binding: ItemAlertCardBinding
    ) : RecyclerView.ViewHolder(binding.root) {

        fun bind(item: AlertItem) {
            val context = itemView.context

            // Target Class & Badge Tint
            val upperLabel = item.label.uppercase()
            binding.tvLabelBadge.text = upperLabel

            val badgeColor = when {
                upperLabel.contains("HUMAN") -> ContextCompat.getColor(context, R.color.color_human)
                upperLabel.contains("DOG") -> ContextCompat.getColor(context, R.color.color_dog)
                upperLabel.contains("TIGER") -> ContextCompat.getColor(context, R.color.color_tiger)
                upperLabel.contains("BEAR") -> ContextCompat.getColor(context, R.color.color_bear)
                else -> Color.parseColor("#38BDF8")
            }
            binding.tvLabelBadge.backgroundTintList = ColorStateList.valueOf(badgeColor)

            // Confidence & Node
            binding.tvConfidenceBadge.text = item.getFormattedConfidence()
            binding.tvDeviceId.text = "Node: ${item.device_id}"

            // Vision Mode (Day / Night)
            val isNight = item.vision_mode.uppercase().contains("NIGHT")
            binding.tvVisionMode.text = if (isNight) "🌙 NIGHT" else "☀️ DAY"

            // Timestamp
            binding.tvTimestamp.text = if (item.created_at.isNotBlank()) item.created_at else "Live Detection"

            // Load Snapshot Image from Server
            val resolvedUrl = ApiClient.resolveSnapshotUrl(item.snapshot_url, context)
            if (resolvedUrl.isNotBlank()) {
                Glide.with(context)
                    .load(resolvedUrl)
                    .transition(DrawableTransitionOptions.withCrossFade())
                    .placeholder(R.drawable.badge_background)
                    .error(R.drawable.ic_notification)
                    .into(binding.ivSnapshot)
            } else {
                binding.ivSnapshot.setImageResource(R.drawable.ic_notification)
            }

            itemView.setOnClickListener {
                onItemClick(item)
            }

            itemView.setOnLongClickListener {
                if (onItemLongClick != null) {
                    onItemLongClick.invoke(item)
                    true
                } else {
                    false
                }
            }
        }
    }

    class AlertDiffCallback : DiffUtil.ItemCallback<AlertItem>() {
        override fun areItemsTheSame(oldItem: AlertItem, newItem: AlertItem): Boolean {
            return oldItem.id == newItem.id
        }

        override fun areContentsTheSame(oldItem: AlertItem, newItem: AlertItem): Boolean {
            return oldItem == newItem
        }
    }
}
