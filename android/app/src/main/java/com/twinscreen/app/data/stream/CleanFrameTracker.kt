package com.twinscreen.app.data.stream

/**
 * Remembers that a frame was lost and the picture carries leftovers of the old one, until a complete
 * frame arrives. The request is repeated because the complete frame can get lost too.
 */
internal class CleanFrameTracker(private val repeatMs: Long = 400L) {
    private var dirty = false
    private var lastRequestMs: Long? = null
    private var waitingFirst = true

    /** A new decoder can only start with a complete frame: anything before it would paint grey. */
    @Synchronized
    fun restart() {
        waitingFirst = true
    }

    /** Whether the decoder can use this frame. If not, a complete one gets requested. */
    @Synchronized
    fun accepts(isKeyFrame: Boolean): Boolean {
        if (isKeyFrame || !waitingFirst) return true
        dirty = true
        return false
    }

    /** The decoder took the frame. */
    @Synchronized
    fun onDecoded(isKeyFrame: Boolean) {
        if (isKeyFrame) waitingFirst = false
    }

    @Synchronized
    fun onLoss() {
        dirty = true
    }

    /** A complete frame was received (not yet decoded): losses reported from now on are newer than it. */
    @Synchronized
    fun onKeyFrame() {
        dirty = false
        lastRequestMs = null
    }

    @Synchronized
    fun shouldRequest(nowMs: Long): Boolean {
        val last = lastRequestMs
        if (!dirty || (last != null && nowMs - last < repeatMs)) return false
        lastRequestMs = nowMs
        return true
    }
}
