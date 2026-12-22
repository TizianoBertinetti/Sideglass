package com.twinscreen.app.data.stream

import android.media.MediaFormat
import android.util.Log
import android.view.Surface
import com.twinscreen.app.data.security.PairingException
import com.twinscreen.app.data.security.Secure
import com.twinscreen.app.data.security.UdpOpener
import com.twinscreen.app.domain.model.StreamStats
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.NonCancellable
import kotlinx.coroutines.cancelAndJoin
import kotlinx.coroutines.channels.BufferOverflow
import kotlinx.coroutines.channels.Channel
import kotlinx.coroutines.currentCoroutineContext
import kotlinx.coroutines.ensureActive
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import kotlinx.coroutines.withTimeoutOrNull
import java.io.DataInputStream
import java.io.DataOutputStream
import java.net.DatagramPacket
import java.net.DatagramSocket
import java.net.InetSocketAddress
import java.net.Socket
import java.net.SocketTimeoutException
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.concurrent.atomic.AtomicLong
import java.util.concurrent.atomic.AtomicReference

/**
 * @param screenSizeMm physical size of this screen (width, height in mm, current orientation),
 *   sent in the hello so the PC can draw the tablet to scale next to its monitors. 0 = unknown.
 * @param keyFor pairing key for the key id announced by the PC (null = not paired).
 */
class TwinScreenStreamClient(
    private val screenSizeMm: Pair<Int, Int> = 0 to 0,
    private val keyFor: (String) -> ByteArray?,
) {
    companion object {
        private const val MAGIC = 0x54574E53 // "TWNS"
        private const val TYPE_CONFIG = 0x01
        private const val TYPE_VIDEO_FRAME = 0x02
        private const val TYPE_TOUCH = 0x03
        private const val TYPE_PING = 0x04
        private const val TYPE_REQUEST_KEYFRAME = 0x05
        private const val TYPE_CLIENT_HELLO = 0x06
        private const val FLAG_KEYFRAME = 0x01
        private const val KEYFRAME_THROTTLE_MS = 250L
        private const val READ_TIMEOUT_MS = 10_000
        private const val TYPE_FEEDBACK = 0x07
        private const val CONFIG_FLAG_INTRA_REFRESH = 0x0001
        private const val CONFIG_FLAG_HEVC = 0x0002
        private const val CLIENT_FLAG_HEVC = 0x0002
        private const val FEEDBACK_INTERVAL_MS = 250L
    }

    private val outputRef = AtomicReference<DataOutputStream?>(null)
    private val activeDecoderRef = AtomicReference<H264Decoder?>(null)
    /** Incremented by every session; only the newest one may own [outputRef]. */
    private val sessionGeneration = java.util.concurrent.atomic.AtomicInteger(0)
    private val sendLock = Any()
    private val lastKeyframeRequestMs = AtomicLong(0L)
    private val touchBuf = ByteBuffer.allocate(20).order(ByteOrder.BIG_ENDIAN)
    private val feedbackBuf = ByteBuffer.allocate(22).order(ByteOrder.BIG_ENDIAN)
    private val keyframeBuf = ByteBuffer.allocate(12).order(ByteOrder.BIG_ENDIAN)

    fun sendTouch(action: Int, xNorm: Int, yNorm: Int) {
        val out = outputRef.get() ?: return
        val x = xNorm.coerceIn(0, 65535)
        val y = yNorm.coerceIn(0, 65535)
        synchronized(sendLock) {
            runCatching {
                touchBuf.clear()
                touchBuf.putInt(MAGIC)
                touchBuf.put(TYPE_TOUCH.toByte())
                touchBuf.put(0)
                touchBuf.put(0)
                touchBuf.put(0)
                touchBuf.putInt(8)
                touchBuf.put((action and 0xFF).toByte())
                touchBuf.put(0)
                touchBuf.putShort(x.toShort())
                touchBuf.putShort(y.toShort())
                touchBuf.putShort(0)
                out.write(touchBuf.array(), 0, 20)
                out.flush()
            }.onFailure { Log.w("TwinScreen", "Control write failed: $it") }
        }
    }

    fun sendRequestKeyFrame() {
        val now = System.currentTimeMillis()
        val prev = lastKeyframeRequestMs.get()
        if (now - prev < KEYFRAME_THROTTLE_MS) return
        if (!lastKeyframeRequestMs.compareAndSet(prev, now)) return

        val out = outputRef.get() ?: return
        // Never write to the TCP socket from the UDP receive thread: on a congested Wi-Fi link the
        // write can block for seconds and freeze video reception with it.
        runCatching {
            controlExecutor.execute {
                synchronized(sendLock) {
                    runCatching {
                        keyframeBuf.clear()
                        keyframeBuf.putInt(MAGIC)
                        keyframeBuf.put(TYPE_REQUEST_KEYFRAME.toByte())
                        keyframeBuf.put(0)
                        keyframeBuf.put(0)
                        keyframeBuf.put(0)
                        keyframeBuf.putInt(0)
                        out.write(keyframeBuf.array(), 0, 12)
                        out.flush()
                    }.onFailure { Log.w("TwinScreen", "Control write failed: $it") }
                }
            }
        }
    }

    private val controlExecutor = java.util.concurrent.Executors.newSingleThreadExecutor { r ->
        Thread(r, "TwinScreen-Control").apply { isDaemon = true }
    }

    fun releaseDecoderSync() {
        activeDecoderRef.getAndSet(null)?.release()
    }

    fun close() {
        releaseDecoderSync()
        controlExecutor.shutdownNow()
    }

    /** Wi-Fi congestion report for the host's rate controller (sent off the UDP thread). */
    private fun sendFeedback(queueDelayMs: Int, lostFrames: Int, recvKbps: Int, rendered: Int) {
        val out = outputRef.get() ?: return
        runCatching {
            controlExecutor.execute {
                synchronized(sendLock) {
                    runCatching {
                        feedbackBuf.clear()
                        feedbackBuf.putInt(MAGIC)
                        feedbackBuf.put(TYPE_FEEDBACK.toByte())
                        feedbackBuf.put(0)
                        feedbackBuf.put(0)
                        feedbackBuf.put(0)
                        feedbackBuf.putInt(10)
                        feedbackBuf.putShort(queueDelayMs.coerceIn(0, 65535).toShort())
                        feedbackBuf.putShort(lostFrames.coerceIn(0, 65535).toShort())
                        feedbackBuf.putInt(recvKbps.coerceAtLeast(0))
                        feedbackBuf.putShort(rendered.coerceIn(0, 65535).toShort())
                        out.write(feedbackBuf.array(), 0, 22)
                        out.flush()
                    }.onFailure { Log.w("TwinScreen", "Control write failed: $it") }
                }
            }
        }
    }

    private fun buildStats(
        dec: H264Decoder?,
        meta: Triple<Int, Int, Int>,
        elapsedMs: Long,
        bytes: Long,
        transport: String,
        drops: Int,
        fec: Int,
    ): StreamStats {
        val rendered = dec?.takeRenderedFrames() ?: 0
        val skipped = dec?.takeDroppedFrames() ?: 0
        val decodeMs = dec?.takeAvgDecodeLatencyMs() ?: 0f
        val fps = ((rendered * 1000L) / elapsedMs.coerceAtLeast(1)).toInt()
        val kbps = ((bytes * 8L) / elapsedMs.coerceAtLeast(1)).toInt()
        Log.i(
            "TwinScreen",
            "stats $transport fps=$fps kbps=$kbps decode=${"%.1f".format(decodeMs)}ms " +
                "skippedOld=$skipped netDrops=$drops fec=$fec codec=${dec?.codecName}",
        )
        val (w, h, tfps) = meta
        return StreamStats(w, h, tfps, fps, kbps, transport, decodeMs, dec?.codecName ?: "")
    }

    private fun minPositive(a: Int, b: Int): Int = when {
        a <= 0 -> b
        b <= 0 -> a
        else -> minOf(a, b)
    }

    private fun sendClientHello(out: DataOutputStream, udpPort: Int, flags: Int) {
        val hevcSupported = H264Decoder.supportsHardwareHevc()
        val avcLimits = H264Decoder.probeLimits(MediaFormat.MIMETYPE_VIDEO_AVC)
        val limits = if (hevcSupported) {
            val hevcLimits = H264Decoder.probeLimits(MediaFormat.MIMETYPE_VIDEO_HEVC)
            DecoderLimits(
                maxWidth = minPositive(avcLimits.maxWidth, hevcLimits.maxWidth),
                maxHeight = minPositive(avcLimits.maxHeight, hevcLimits.maxHeight),
                maxBlocksPerFrame = minPositive(avcLimits.maxBlocksPerFrame, hevcLimits.maxBlocksPerFrame),
                name = "${avcLimits.name}+${hevcLimits.name}",
            )
        } else {
            avcLimits
        }
        val finalFlags = flags or if (hevcSupported) CLIENT_FLAG_HEVC else 0
        Log.i("TwinScreen", "Decoder limits (hevc=$hevcSupported): $limits flags=$finalFlags")
        val buf = ByteBuffer.allocate(28).order(ByteOrder.BIG_ENDIAN).apply {
            putInt(MAGIC)
            put(TYPE_CLIENT_HELLO.toByte())
            put(0)
            put(0)
            put(0)
            putInt(16)
            putShort(udpPort.toShort())
            putShort(finalFlags.toShort())
            putShort(limits.maxWidth.coerceIn(0, 65535).toShort())
            putShort(limits.maxHeight.coerceIn(0, 65535).toShort())
            putInt(limits.maxBlocksPerFrame)
            putShort(screenSizeMm.first.coerceIn(0, 65535).toShort())
            putShort(screenSizeMm.second.coerceIn(0, 65535).toShort())
        }
        synchronized(sendLock) {
            out.write(buf.array(), 0, 28)
            out.flush()
        }
    }

    suspend fun streamToSurface(
        hostIp: String,
        port: Int,
        surface: Surface,
        onStats: (StreamStats) -> Unit,
        onError: (message: String, needsUser: Boolean) -> Unit,
    ) = withContext(Dispatchers.IO) {
        var socket: Socket? = null
        var udpSocket: DatagramSocket? = null
        var udpJob: Job? = null
        var decoder: H264Decoder? = null
        var myOut: DataOutputStream? = null
        var closer: Job? = null
        val generation = sessionGeneration.incrementAndGet()

        try {
            socket = Socket().apply {
                tcpNoDelay = true
                receiveBufferSize = 1024 * 1024
                // The host sends at least a Ping every 2 s: a silent link for this long is dead
                // (e.g. Wi-Fi dropped without a FIN) and must end the session so it reconnects.
                soTimeout = READ_TIMEOUT_MS
            }
            // Blocking socket calls ignore coroutine cancellation. Close the socket as soon as this
            // session is cancelled so connect()/reads end and the decoder (only one 1080p60 session
            // fits in the Snapdragon 680 VPU) is released before the next session needs it.
            val sessionSocket = socket
            closer = launch {
                try {
                    kotlinx.coroutines.awaitCancellation()
                } finally {
                    runCatching { sessionSocket.close() }
                    runCatching { udpSocket?.close() }
                }
            }
            sessionSocket.connect(InetSocketAddress(hostIp, port), 5000)
            // Nothing is read or written before both sides prove they share the pairing key.
            val session = Secure.clientHandshake(sessionSocket, keyFor)

            val input = DataInputStream(session.input)
            // connect() blocks and ignores coroutine cancellation: if this session was superseded
            // meanwhile (surface recreated, new launch intent), give up before touching shared state.
            currentCoroutineContext().ensureActive()
            if (generation != sessionGeneration.get()) throw java.util.concurrent.CancellationException("superseded")
            val out = DataOutputStream(session.output)
            myOut = out

            val useUdp = hostIp != "127.0.0.1" && hostIp != "localhost"
            val transportName = if (useUdp) "UDP" else "TCP"

            if (useUdp) {
                udpSocket = DatagramSocket(0).apply {
                    receiveBufferSize = 1024 * 1024
                    soTimeout = 250
                }
                sendClientHello(out, udpSocket.localPort, 1)
            } else {
                sendClientHello(out, 0, 0)
            }
            outputRef.set(out)

            var width = 1664
            var height = 1040
            var targetFps = 60
            val decoderRef = AtomicReference<H264Decoder?>(null)
            val intraRefreshRef = java.util.concurrent.atomic.AtomicBoolean(false)
            val awaitingKeyFrameRef = AtomicReference<java.util.concurrent.atomic.AtomicBoolean?>(null)
            val pendingReassemblerReset = java.util.concurrent.atomic.AtomicBoolean(false)
            val statsMetaRef = AtomicReference(Triple(width, height, targetFps))

            if (useUdp && udpSocket != null) {
                val activeUdp = udpSocket
                udpJob = CoroutineScope(currentCoroutineContext() + Dispatchers.IO).launch {
                    val reassembler = UdpFrameReassembler()
                    val delay = NetworkDelayEstimator()
                    val pktBuf = ByteArray(2048)
                    val packet = DatagramPacket(pktBuf, pktBuf.size)
                    val opener = UdpOpener(session.udpKey)
                    val plainBuf = ByteArray(2048)
                    var bytesInWindow = 0L
                    var dropsInWindow = 0
                    var windowStartMs = System.currentTimeMillis()
                    var feedbackBytes = 0L
                    var lastFeedbackMs = windowStartMs
                    var lastQueueMs = 0
                    val awaitingKeyFrame = java.util.concurrent.atomic.AtomicBoolean(true)
                    awaitingKeyFrameRef.set(awaitingKeyFrame)

                    class PendingFrame(val data: ByteArray, val size: Int, val isKeyFrame: Boolean)

                    val framePool = java.util.concurrent.ArrayBlockingQueue<ByteArray>(3)
                    val decodeChannel = Channel<PendingFrame>(
                        capacity = 1,
                        onBufferOverflow = BufferOverflow.DROP_OLDEST,
                        onUndeliveredElement = { dropped ->
                            framePool.offer(dropped.data)
                            if (!intraRefreshRef.get()) {
                                awaitingKeyFrame.set(true)
                                sendRequestKeyFrame()
                            }
                        },
                    )

                    val decodeJob = launch(Dispatchers.IO) {
                        for (frame in decodeChannel) {
                            try {
                                val dec = decoderRef.get() ?: continue
                                if (dec.isFailed) {
                                    runCatching { sessionSocket.close() }
                                    break
                                }
                                if (awaitingKeyFrame.get() && !frame.isKeyFrame) {
                                    sendRequestKeyFrame()
                                } else {
                                    if (frame.isKeyFrame) awaitingKeyFrame.set(false)
                                    if (!dec.decodeAccessUnit(frame.data, frame.size, frame.isKeyFrame)) {
                                        if (dec.isFailed) {
                                            runCatching { sessionSocket.close() }
                                            break
                                        }
                                        if (!intraRefreshRef.get()) {
                                            awaitingKeyFrame.set(true)
                                            sendRequestKeyFrame()
                                        }
                                    }
                                }
                            } finally {
                                framePool.offer(frame.data)
                            }
                        }
                    }

                    fun onLoss() {
                        dropsInWindow++
                        if (!intraRefreshRef.get()) {
                            awaitingKeyFrame.set(true)
                            sendRequestKeyFrame()
                        }
                    }

                    fun periodic() {
                        val now = System.currentTimeMillis()
                        if (now - lastFeedbackMs >= FEEDBACK_INTERVAL_MS) {
                            val elapsed = now - lastFeedbackMs
                            lastQueueMs = delay.takeQueueDelayMs()
                            sendFeedback(lastQueueMs, reassembler.takeLostFrames(), ((feedbackBytes * 8L) / elapsed.coerceAtLeast(1)).toInt(), decoderRef.get()?.renderedTotal ?: 0)
                            feedbackBytes = 0L
                            lastFeedbackMs = now
                        }
                        val elapsed = now - windowStartMs
                        if (elapsed >= 1000L) {
                            val fec = reassembler.takeFecRecoveredCount()
                            onStats(
                                buildStats(decoderRef.get(), statsMetaRef.get(), elapsed, bytesInWindow, "UDP", dropsInWindow, fec)
                                    .copy(netQueueMs = lastQueueMs),
                            )
                            bytesInWindow = 0L
                            dropsInWindow = 0
                            windowStartMs = now
                        }
                    }

                    try {
                        while (isActive) {
                            try {
                                activeUdp.receive(packet)
                            } catch (_: SocketTimeoutException) {
                                if (pendingReassemblerReset.getAndSet(false)) {
                                    reassembler.resetAll()
                                } else if (reassembler.hasIncompleteFrame()) {
                                    reassembler.resetIncomplete()
                                    onLoss()
                                }
                                periodic()
                                continue
                            } catch (_: Exception) {
                                break
                            }

                            if (pendingReassemblerReset.getAndSet(false)) {
                                reassembler.resetAll()
                            }
                            // Forged, altered or repeated datagrams are dropped here.
                            val plainLen = opener.open(pktBuf, packet.length, plainBuf)
                            if (plainLen < 0) {
                                periodic()
                                continue
                            }
                            feedbackBytes += packet.length
                            val res = reassembler.onDatagram(plainBuf, plainLen)
                            if (reassembler.lastPacketAccepted) {
                                delay.onPacket(reassembler.lastSendTsUs, System.nanoTime() / 1000L)
                            }
                            when (res) {
                                UdpFrameReassembler.ReassemblyResult.Incomplete -> Unit
                                UdpFrameReassembler.ReassemblyResult.FrameDropped -> onLoss()
                                is UdpFrameReassembler.ReassemblyResult.Complete -> {
                                    bytesInWindow += res.size
                                    if (res.hadGap && !res.isKeyFrame && !intraRefreshRef.get()) {
                                        onLoss()
                                    } else if (decoderRef.get() != null) {
                                        val copyBuf = framePool.poll()?.takeIf { it.size >= res.size }
                                            ?: ByteArray(maxOf(res.size, 256 * 1024))
                                        System.arraycopy(res.data, 0, copyBuf, 0, res.size)
                                        decodeChannel.trySend(PendingFrame(copyBuf, res.size, res.isKeyFrame))
                                    }
                                }
                            }
                            periodic()
                        }
                    } finally {
                        decodeChannel.close()
                        decodeJob.cancel()
                    }
                }
            }

            var frameBuffer = ByteArray(256 * 1024)
            var bytesInWindow = 0L
            var windowStartMs = System.currentTimeMillis()

            while (currentCoroutineContext().isActive) {
                val magic = input.readInt()
                if (magic != MAGIC) {
                    throw IllegalStateException("Protocol desync (bad magic: 0x${magic.toString(16)})")
                }

                val packetType = input.readUnsignedByte()
                val packetFlags = input.readUnsignedByte()
                input.readUnsignedByte() // reserved
                input.readUnsignedByte() // reserved
                val payloadLen = input.readInt()

                if (payloadLen < 0 || payloadLen > 8 * 1024 * 1024) {
                    throw IllegalStateException("Invalid payload length: $payloadLen")
                }

                when (packetType) {
                    TYPE_CONFIG -> {
                        if (payloadLen >= 8) {
                            width = input.readUnsignedShort()
                            height = input.readUnsignedShort()
                            targetFps = input.readUnsignedShort()
                            val cfgFlags = input.readUnsignedShort()
                            intraRefreshRef.set((cfgFlags and CONFIG_FLAG_INTRA_REFRESH) != 0)
                            if (payloadLen > 8) {
                                input.skipBytes(payloadLen - 8)
                            }
                            val useHevc = (cfgFlags and CONFIG_FLAG_HEVC) != 0
                            val mime = if (useHevc) MediaFormat.MIMETYPE_VIDEO_HEVC else MediaFormat.MIMETYPE_VIDEO_AVC
                            statsMetaRef.set(Triple(width, height, targetFps))
                            pendingReassemblerReset.set(true)
                            awaitingKeyFrameRef.get()?.set(true)
                            decoderRef.set(null)
                            decoder?.let { dec ->
                                activeDecoderRef.compareAndSet(dec, null)
                                dec.release()
                            }
                            decoder = null
                            val created = H264Decoder(surface, width, height, targetFps, mime)
                            decoder = created
                            activeDecoderRef.set(created)
                            decoderRef.set(created)
                            if (useUdp) {
                                sendRequestKeyFrame()
                            }
                            onStats(StreamStats(width, height, targetFps, 0, 0, transportName, codec = decoder?.codecName ?: ""))
                        } else {
                            input.skipBytes(payloadLen)
                        }
                    }

                    TYPE_VIDEO_FRAME -> {
                        if (payloadLen > frameBuffer.size) {
                            frameBuffer = ByteArray(payloadLen)
                        }
                        input.readFully(frameBuffer, 0, payloadLen)

                        val activeDecoder = decoder ?: H264Decoder(surface, width, height, targetFps).also {
                            decoder = it
                            activeDecoderRef.set(it)
                            decoderRef.set(it)
                        }
                        if (activeDecoder.isFailed) {
                            throw IllegalStateException("Hardware decoder failed")
                        }

                        val isKeyFrame = (packetFlags and FLAG_KEYFRAME) != 0
                        if (!activeDecoder.decodeAccessUnit(frameBuffer, payloadLen, isKeyFrame)) {
                            sendRequestKeyFrame()
                        }
                        bytesInWindow += payloadLen

                        val now = System.currentTimeMillis()
                        val elapsed = now - windowStartMs
                        if (elapsed >= 1000L) {
                            onStats(buildStats(activeDecoder, Triple(width, height, targetFps), elapsed, bytesInWindow, "TCP", 0, 0))
                            bytesInWindow = 0L
                            windowStartMs = now
                        }
                    }

                    TYPE_PING -> {
                        if (payloadLen > 0) {
                            input.skipBytes(payloadLen)
                        }
                    }

                    else -> {
                        input.skipBytes(payloadLen)
                    }
                }
            }
        } catch (ex: Exception) {
            Log.w("TwinScreen", "Stream ended: ${ex.javaClass.simpleName}: ${ex.message}")
            if (currentCoroutineContext().isActive && ex !is java.util.concurrent.CancellationException) {
                onError(ex.message ?: "Conexión perdida", ex is PairingException)
            }
        } finally {
            closer?.cancel()
            // Only clear the shared writer if it is still ours: a newer session may already have
            // installed its own (otherwise touches/feedback of that session go nowhere).
            myOut?.let { outputRef.compareAndSet(it, null) }
            runCatching { udpSocket?.close() }
            withContext(NonCancellable) {
                withTimeoutOrNull(1000L) { udpJob?.cancelAndJoin() }
            }
            decoder?.let { dec ->
                activeDecoderRef.compareAndSet(dec, null)
                dec.release()
            }
            runCatching { socket?.close() }
        }
    }
}
