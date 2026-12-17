package com.twinscreen.app.data.stream

import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test

class NetworkDelayEstimatorTest {

    @Test
    fun `constant delay with arbitrary clock offset reports no queueing`() {
        val est = NetworkDelayEstimator()
        val offset = 1_234_567_890L // unrelated clocks
        for (i in 0 until 200) {
            val send = i * 1000L
            est.onPacket(send.toInt(), send + offset + 3_000)
        }
        assertEquals(0, est.takeQueueDelayMs())
    }

    @Test
    fun `growing queue is reported above the baseline`() {
        val est = NetworkDelayEstimator()
        for (i in 0 until 50) est.onPacket((i * 1000).toInt(), i * 1000L + 5_000)
        est.takeQueueDelayMs()
        // Next packets wait an extra 40 ms in the access point.
        for (i in 50 until 100) est.onPacket((i * 1000).toInt(), i * 1000L + 5_000 + 40_000)
        assertEquals(40, est.takeQueueDelayMs())
    }

    @Test
    fun `wrapping 32-bit timestamps do not break the estimate`() {
        val est = NetworkDelayEstimator()
        val start = 0xFFFF_F000L // close to the u32 wrap
        for (i in 0 until 100) {
            val send = start + i * 100L
            est.onPacket(send.toInt(), 50_000_000_000L + i * 100L)
        }
        assertTrue(est.takeQueueDelayMs() <= 1)
    }
}
