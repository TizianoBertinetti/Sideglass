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

    @Test
    fun `a longer path becomes the new baseline after two buckets`() {
        val est = NetworkDelayEstimator(bucketDurationUs = 10_000)
        for (t in 0L until 10_000 step 1000) est.onPacket(t.toInt(), t + 5_000)
        for (t in 10_000L until 20_000 step 1000) est.onPacket(t.toInt(), t + 45_000)
        assertTrue(est.takeQueueDelayMs() >= 15) // todavía compara con el camino anterior
        for (t in 20_000L until 60_000 step 1000) est.onPacket(t.toInt(), t + 45_000)
        est.takeQueueDelayMs()
        for (t in 60_000L until 70_000 step 1000) est.onPacket(t.toInt(), t + 45_000)
        assertEquals(0, est.takeQueueDelayMs())
    }
}
