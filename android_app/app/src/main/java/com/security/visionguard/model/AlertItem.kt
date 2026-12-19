package com.security.visionguard.model

import com.google.gson.annotations.SerializedName
import java.io.Serializable

data class AlertItem(
    @SerializedName("id")
    val id: Long = System.currentTimeMillis(),

    @SerializedName("device_id")
    val device_id: String = "Unit 1",

    @SerializedName("label")
    val label: String = "HUMAN",

    @SerializedName("confidence")
    val confidence: Float = 0.90f,

    @SerializedName("vision_mode")
    val vision_mode: String = "DAY",

    @SerializedName("snapshot_path")
    val snapshot_path: String? = null,

    @SerializedName("snapshot_url")
    val snapshot_url: String = "",

    @SerializedName("created_at")
    val created_at: String = ""
) : Serializable {

    fun getFormattedConfidence(): String {
        return "${(confidence * 100).toInt()}%"
    }

    fun getTargetDisplayLabel(): String {
        return label.uppercase()
    }
}

data class AlertResponse(
    @SerializedName("success")
    val success: Boolean = false,

    @SerializedName("total")
    val total: Int = 0,

    @SerializedName("alerts")
    val alerts: List<AlertItem> = emptyList()
)
