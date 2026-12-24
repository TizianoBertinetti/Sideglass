package com.twinscreen.app.data.stream

import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class CleanFrameTrackerTest {
    @Test
    fun asksOnlyAfterALossAndRepeatsUntilAKeyFrameArrives() {
        val t = CleanFrameTracker(repeatMs = 400)
        assertFalse(t.shouldRequest(0))
        t.onLoss()
        assertTrue(t.shouldRequest(10))
        assertFalse(t.shouldRequest(200))
        assertTrue(t.shouldRequest(410)) // the complete frame got lost too
        t.onKeyFrame()
        assertFalse(t.shouldRequest(2000))
    }

    @Test
    fun aLossRightAfterTheKeyFrameIsNotSwallowed() {
        val t = CleanFrameTracker(repeatMs = 400)
        t.onLoss()
        assertTrue(t.shouldRequest(0))
        t.onKeyFrame()
        t.onLoss()
        assertTrue(t.shouldRequest(20))
    }
}
