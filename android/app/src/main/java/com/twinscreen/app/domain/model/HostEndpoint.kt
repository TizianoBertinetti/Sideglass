package com.twinscreen.app.domain.model

data class HostEndpoint(
    val hostname: String,
    val ip: String,
    val port: Int = 55101,
    val width: Int = 1920,
    val height: Int = 1200,
    val fps: Int = 60,
    val lastSeenMs: Long = System.currentTimeMillis(),
    /** Public id of the PC's pairing key ("" = unknown: manual or USB). */
    val keyId: String = "",
    /** False for a PC that still announces itself with the old, unencrypted protocol. */
    val compatible: Boolean = true,
)

data class StreamStats(
    val width: Int = 0,
    val height: Int = 0,
    val targetFps: Int = 60,
    val currentFps: Int = 0,
    val kbps: Int = 0,
    val transport: String = "TCP",
    val decodeMs: Float = 0f,
    val codec: String = "",
    val netQueueMs: Int = 0,
)
