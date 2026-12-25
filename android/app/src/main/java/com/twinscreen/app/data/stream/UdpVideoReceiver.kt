package com.twinscreen.app.data.stream

import com.twinscreen.app.data.security.UdpOpener
import com.twinscreen.app.domain.model.StreamStats
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.channels.BufferOverflow
import kotlinx.coroutines.channels.Channel
import kotlinx.coroutines.coroutineScope
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import java.io.IOException
import java.net.DatagramPacket
import java.net.DatagramSocket
import java.net.SocketTimeoutException
import java.util.concurrent.ArrayBlockingQueue
import java.util.concurrent.atomic.AtomicBoolean

/**
 * Video por Wi-Fi: recibe los datagramas, rearma los cuadros, los decodifica en otro hilo y le cuenta a la
 * PC cómo viene la red.
 *
 * @param decoder the decoder of the session right now (null while it is being replaced).
 * @param onDecoderFailed the session cannot go on with this decoder.
 */
internal class UdpVideoReceiver(
    private val socket: DatagramSocket,
    key: ByteArray,
    private val control: ControlWriter,
    private val decoder: () -> H264Decoder?,
    private val format: () -> StreamFormat,
    private val onStats: (StreamStats) -> Unit,
    private val onDecoderFailed: () -> Unit,
) {
    private class PendingFrame(val data: ByteArray, val size: Int, val isKeyFrame: Boolean)

    private val opener = UdpOpener(key)
    private val reassembler = UdpFrameReassembler()
    private val delay = NetworkDelayEstimator()
    private val stats = StatsWindow("UDP")

    // After a loss the decoder keeps going (smooth, with leftovers) while the PC sends a
    // complete frame. Not every encoder heals the picture by itself.
    private val clean = CleanFrameTracker()
    private val resetRequested = AtomicBoolean(false)

    // Wi-Fi delivers frames in small bunches. Each one depends on the previous, so all of
    // them are decoded; only a real pile-up drops one (and then a complete one is asked).
    private val framePool = ArrayBlockingQueue<ByteArray>(DECODE_QUEUE + 2)
    private val frames = Channel<PendingFrame>(
        capacity = DECODE_QUEUE,
        onBufferOverflow = BufferOverflow.DROP_OLDEST,
        onUndeliveredElement = { dropped ->
            framePool.offer(dropped.data)
            clean.onLoss()
        },
    )

    private var feedbackBytes = 0L
    private var lastFeedbackMs = System.currentTimeMillis()
    private var lastQueueMs = 0
    private var receivedAny = false

    /** The PC announced a new format: what was half received no longer counts. Any thread. */
    fun onNewFormat() {
        resetRequested.set(true)
        clean.restart()
    }

    /** Returns when the socket is closed or the coroutine is cancelled. */
    suspend fun run() = coroutineScope {
        val decoding = launch(Dispatchers.IO) { decodeLoop() }
        try {
            receiveLoop()
        } finally {
            frames.close()
            decoding.cancel()
        }
    }

    private suspend fun decodeLoop() {
        for (frame in frames) {
            try {
                val dec = decoder() ?: continue
                if (dec.isFailed || !decode(dec, frame)) {
                    onDecoderFailed()
                    break
                }
            } finally {
                framePool.offer(frame.data)
            }
        }
    }

    /** False when the decoder died; a frame it could not take only asks for a complete one. */
    private fun decode(dec: H264Decoder, frame: PendingFrame): Boolean {
        if (!clean.accepts(frame.isKeyFrame)) return true
        if (dec.decodeAccessUnit(frame.data, frame.size, frame.isKeyFrame)) {
            clean.onDecoded(frame.isKeyFrame)
            return true
        }
        if (dec.isFailed) return false
        clean.onLoss()
        return true
    }

    private fun CoroutineScope.receiveLoop() {
        val sealed = ByteArray(DATAGRAM_SIZE)
        val plain = ByteArray(DATAGRAM_SIZE)
        val packet = DatagramPacket(sealed, sealed.size)
        while (isActive) {
            val received = try {
                packet.length = sealed.size
                socket.receive(packet)
                true
            } catch (_: SocketTimeoutException) {
                false
            } catch (_: IOException) {
                break // the session closed the socket
            }
            if (received) onPacket(sealed, packet.length, plain) else onSilence()
            reportIfDue()
        }
    }

    private fun onSilence() {
        if (resetRequested.getAndSet(false)) {
            reassembler.resetAll()
        } else if (reassembler.hasIncompleteFrame()) {
            reassembler.resetIncomplete()
            onLoss()
        }
    }

    private fun onPacket(sealed: ByteArray, length: Int, plain: ByteArray) {
        if (resetRequested.getAndSet(false)) reassembler.resetAll()
        // Forged, altered or repeated datagrams are dropped here.
        val size = opener.open(sealed, length, plain)
        if (size < 0) return
        feedbackBytes += length
        receivedAny = true
        onDatagram(plain, size)
    }

    private fun onDatagram(plain: ByteArray, size: Int) {
        val result = reassembler.onDatagram(plain, size)
        if (reassembler.lastPacketAccepted) delay.onPacket(reassembler.lastSendTsUs, System.nanoTime() / 1000L)
        when (result) {
            UdpFrameReassembler.ReassemblyResult.Incomplete -> Unit
            UdpFrameReassembler.ReassemblyResult.FrameDropped -> onLoss()
            is UdpFrameReassembler.ReassemblyResult.Complete -> {
                stats.onFrame(result.size)
                if (result.isKeyFrame) clean.onKeyFrame() else if (result.hadGap) onLoss()
                if (decoder() != null) enqueue(result)
            }
        }
    }

    private fun enqueue(frame: UdpFrameReassembler.ReassemblyResult.Complete) {
        val copy = framePool.poll()?.takeIf { it.size >= frame.size } ?: ByteArray(maxOf(frame.size, MIN_FRAME_BUFFER))
        System.arraycopy(frame.data, 0, copy, 0, frame.size)
        frames.trySend(PendingFrame(copy, frame.size, frame.isKeyFrame))
    }

    private fun onLoss() {
        stats.onLoss()
        clean.onLoss()
    }

    private fun reportIfDue() {
        val now = System.currentTimeMillis()
        if (clean.shouldRequest(now)) control.requestKeyFrame()
        val elapsed = now - lastFeedbackMs
        if (elapsed >= FEEDBACK_INTERVAL_MS) {
            lastQueueMs = delay.takeQueueDelayMs()
            val kbps = (feedbackBytes * 8L / elapsed).toInt()
            control.feedback(lastQueueMs, reassembler.takeLostFrames(), kbps, decoder()?.renderedTotal ?: 0)
            feedbackBytes = 0L
            lastFeedbackMs = now
        }
        // Until the first datagram, the PC may be sending over TCP, which reports its own.
        if (!receivedAny) return
        stats.takeIfDue(decoder(), format(), lastQueueMs, reassembler::takeFecRecoveredCount)?.let(onStats)
    }

    companion object {
        /** Short, so losses and reports are noticed even when nothing arrives. */
        const val RECEIVE_TIMEOUT_MS = 250

        /** Frames waiting for the decoder: about 90 ms at 90 fps. */
        private const val DECODE_QUEUE = 8
        private const val FEEDBACK_INTERVAL_MS = 250L
        private const val DATAGRAM_SIZE = 2048
        private const val MIN_FRAME_BUFFER = 256 * 1024
    }
}
