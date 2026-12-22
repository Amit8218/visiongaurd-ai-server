package com.security.visionguard.api

import com.security.visionguard.model.AlertResponse
import retrofit2.http.Body
import retrofit2.http.DELETE
import retrofit2.http.GET
import retrofit2.http.POST
import retrofit2.http.Query

data class VerifyKeyRequest(
    val access_key: String,
    val fcm_token: String = "",
    val device_name: String = ""
)

data class VerifyKeyResponse(
    val success: Boolean = false,
    val authorized: Boolean = false,
    val label: String = "",
    val role: String = "user",
    val error: String? = null
)

data class LogoutRequest(
    val access_key: String,
    val fcm_token: String = ""
)

data class DeviceConfig(
    val device_id: String = "Unit 1",
    val switch_mode: String = "manual",
    val manual_vision: String = "day",
    val night_start: String = "18:30",
    val night_end: String = "06:00",
    val ldr_dark_high: Boolean = true,
    val ldr_samples: Int = 50,
    val ldr_threshold: Int = 2000,
    val night_cam_ip: String = "192.168.4.2",
    val threshold: Int = 40,
    val wifi_ssid: String = "",
    val wifi_password: String = "",
    val version: Int = 1,
    val server_time_hhmm: String? = null
)

data class DeviceConfigResponse(
    val success: Boolean = false,
    val config: DeviceConfig? = null,
    val error: String? = null
)

interface AlertApiService {

    @GET("api/v1/alerts")
    suspend fun getAlerts(
        @Query("limit") limit: Int = 50,
        @Query("offset") offset: Int = 0
    ): AlertResponse

    @GET("api/v1/health")
    suspend fun checkHealth(): Map<String, Any>

    @POST("api/v1/alerts/simulate")
    suspend fun simulateAlert(): Map<String, Any>

    @POST("api/v1/auth/verify")
    suspend fun verifyAccessKey(@Body body: VerifyKeyRequest): VerifyKeyResponse

    @POST("api/v1/auth/logout")
    suspend fun logoutDevice(@Body body: LogoutRequest): Map<String, Any>

    @GET("api/v1/device/config")
    suspend fun getDeviceConfig(
        @Query("device_id") deviceId: String = "Unit 1"
    ): DeviceConfigResponse

    @POST("api/v1/device/config")
    suspend fun updateDeviceConfig(@Body body: DeviceConfig): DeviceConfigResponse

    @DELETE("api/v1/alerts")
    suspend fun deleteAlert(@Query("id") id: Long): Map<String, Any>

    @DELETE("api/v1/alerts")
    suspend fun clearAllAlerts(@Query("all") all: Boolean = true): Map<String, Any>
}
