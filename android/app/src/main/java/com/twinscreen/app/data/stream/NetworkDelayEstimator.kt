package com.twinscreen.app.data.stream

/**
 * Estimates how much the Wi-Fi path is queueing ("bufferbloat") from per-packet send timestamps.
 *
 * Host and tablet clocks are unrelated, so the raw one-way delay (arrival - send) carries an unknown
 * constant offset. Its *minimum* over a recent window is the empty-queue delay; anything above it is
 * time spent waiting in a buffer (AP, NIC, driver). That excess rises before packets are lost, which
 * lets the host lower the bitrate early (the idea behind WebRTC's delay-based congestion control).
 *
 * Timestamps are 32-bit microseconds that wrap; all comparisons use wrapping Int arithmetic.
 */
class NetworkDelayEstimator(
    private val bucketDurationUs: Long = 5_000_000L,
) {
    private var hasCurrent = false
    private var currentMin = 0
    private var previousMin = 0
    private var hasPrevious = false
    private var bucketStartUs = Long.MIN_VALUE

    private var sumExcessUs = 0L
    private var samples = 0

    /** @param sendTsUs host timestamp from the datagram, @param arrivalUs local monotonic microseconds. */
    fun onPacket(sendTsUs: Int, arrivalUs: Long) {
        val d = arrivalUs.toInt() - sendTsUs // offset + one-way delay, modulo 2^32

        if (bucketStartUs == Long.MIN_VALUE) bucketStartUs = arrivalUs
        if (arrivalUs - bucketStartUs >= bucketDurationUs) {
            // Rotate: baseline = min of the last two buckets, so clock drift and route changes are
            // forgotten after ~10 s while a short burst of queueing is never taken as the baseline.
            previousMin = currentMin
            hasPrevious = hasCurrent
            hasCurrent = false
            bucketStartUs = arrivalUs
        }
        if (!hasCurrent || d - currentMin < 0) {
            currentMin = d
            hasCurrent = true
        }

        val base = if (hasPrevious && previousMin - currentMin < 0) previousMin else currentMin
        val excess = d - base
        if (excess >= 0) {
            sumExcessUs += excess
            samples++
        }
    }

    /** Average queueing delay since the previous call, in milliseconds. */
    fun takeQueueDelayMs(): Int {
        val ms = if (samples == 0) 0 else (sumExcessUs / samples / 1000L).toInt()
        sumExcessUs = 0
        samples = 0
        return ms.coerceIn(0, 65535)
    }
}
