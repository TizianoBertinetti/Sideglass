package com.twinscreen.app.data.stream

import android.util.Log
import java.io.OutputStream
import java.util.concurrent.Executors
import java.util.concurrent.atomic.AtomicLong
import java.util.concurrent.atomic.AtomicReference

/** Sends control packets to the PC of the current session. Without a session they are dropped. */
internal class ControlWriter {
    private val output = AtomicReference<OutputStream?>(null)
    private val lock = Any()
    private val lastKeyframeRequestMs = AtomicLong(0L)
    private val executor = Executors.newSingleThreadExecutor { r ->
        Thread(r, "TwinScreen-Control").apply { isDaemon = true }
    }

    fun open(out: OutputStream) = output.set(out)

    /** Only if it is still ours: a newer session may already have installed its own. */
    fun close(out: OutputStream) {
        output.compareAndSet(out, null)
    }

    fun shutdown() {
        executor.shutdownNow()
    }

    fun touch(action: Int, xNorm: Int, yNorm: Int) = write(ControlPackets.touch(action, xNorm, yNorm))

    fun requestKeyFrame() {
        val now = System.currentTimeMillis()
        val prev = lastKeyframeRequestMs.get()
        if (now - prev < KEYFRAME_THROTTLE_MS || !lastKeyframeRequestMs.compareAndSet(prev, now)) return
        writeLater(ControlPackets.requestKeyFrame())
    }

    /** Wi-Fi congestion report for the host's rate controller. */
    fun feedback(queueDelayMs: Int, lostFrames: Int, recvKbps: Int, rendered: Int) =
        writeLater(ControlPackets.feedback(queueDelayMs, lostFrames, recvKbps, rendered))

    /** Straight to [out], before the session is open. Throws if the link is down. */
    fun sendTo(out: OutputStream, packet: ByteArray) = synchronized(lock) {
        out.write(packet)
        out.flush()
    }

    // Never write to the TCP socket from the UDP receive thread: on a congested Wi-Fi link the
    // write can block for seconds and freeze video reception with it.
    private fun writeLater(packet: ByteArray) {
        val out = output.get() ?: return
        runCatching { executor.execute { write(packet, out) } }
    }

    private fun write(packet: ByteArray, out: OutputStream? = output.get()) {
        out ?: return
        runCatching { sendTo(out, packet) }.onFailure { Log.w("TwinScreen", "Control write failed: $it") }
    }

    private companion object {
        const val KEYFRAME_THROTTLE_MS = 100L
    }
}
